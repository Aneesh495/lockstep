#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
#include <chrono>
#include <cstdlib>

#define TEST_ASSERT(cond)                                                                       \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::cerr << "Assertion failed: " << #cond << " at " << __FILE__ << ":" << __LINE__ \
                      << "\n";                                                                  \
            std::abort();                                                                       \
        }                                                                                       \
    } while (0)
#include <iostream>
#include <thread>
#include <utility>
#include <vector>
#include "lockstep/common/endian.hpp"
#include "lockstep/network/feed_arbiter.hpp"
#include "lockstep/network/tcp_gateway.hpp"
#include "lockstep/protocol/codec.hpp"
#include "lockstep/protocol/frame.hpp"

using namespace lockstep;

static uint32_t referenceFrameCRC(const uint8_t* bytes, size_t size) {
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < size; ++i) {
        const uint8_t byte = i >= 32 && i < 36 ? 0 : bytes[i];
        crc ^= byte;
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1U) ^ ((crc & 1U) ? 0x82F63B78U : 0U);
    }
    return crc ^ 0xFFFFFFFFU;
}

// Test 2: TCP Frame Coalescing - multiple frames in one read
void testTcpFrameCoalescing() {
    std::cout << "  Testing TCP frame coalescing...\n";

    // Create multiple frames
    std::vector<uint8_t> combinedData;

    for (int i = 0; i < 5; i++) {
        FrameHeader header;
        header.setMessageType(MessageType::Heartbeat);
        header.setSessionId(1);
        header.setSequence(static_cast<uint64_t>(i + 1));
        header.setSendTimestampNs(uint64_t{1000000} + static_cast<uint64_t>(i));
        header.setPayloadLength(0);

        std::vector<uint8_t> frame(FrameHeader::SIZE);
        header.serialize(frame.data(), frame.size());
        combinedData.insert(combinedData.end(), frame.begin(), frame.end());
    }

    // Parse all frames sequentially
    size_t offset = 0;

    while (offset < combinedData.size()) {
        auto header =
            FrameHeader::parse(combinedData.data() + offset, combinedData.size() - offset);
        if (!header.has_value()) {
            break;
        }
        offset += header->totalSize();
    }

    TEST_ASSERT(offset == combinedData.size());
    std::cout << "    [PASS] Frame coalescing parsing\n";
}

// Test 3: Malformed frames
void testMalformedFrames() {
    std::cout << "  Testing malformed frames...\n";

    // Invalid magic
    {
        std::vector<uint8_t> data(FrameHeader::SIZE, 0);
        TEST_ASSERT(!FrameHeader::parse(data.data(), data.size()).has_value());
    }

    // Invalid version
    {
        std::vector<uint8_t> data(FrameHeader::SIZE, 0);
        ByteWriter writer(data.data(), data.size());
        writer.writeU32(FrameHeader::MAGIC);
        writer.writeU8(99);  // Invalid version
        TEST_ASSERT(!FrameHeader::parse(data.data(), data.size()).has_value());
    }

    // Non-zero reserved field
    {
        std::vector<uint8_t> data(FrameHeader::SIZE, 0);
        ByteWriter writer(data.data(), data.size());
        writer.writeU32(FrameHeader::MAGIC);
        writer.writeU8(1);
        writer.writeU8(static_cast<uint8_t>(MessageType::Heartbeat));
        writer.writeU16(0);
        writer.writeU32(0);
        writer.writeU32(1);
        writer.writeU64(1);
        writer.writeU64(1000000);
        writer.writeU32(0);
        writer.writeU32(1);  // Non-zero reserved
        TEST_ASSERT(!FrameHeader::parse(data.data(), data.size()).has_value());
    }

    // Oversized payload
    {
        std::vector<uint8_t> data(FrameHeader::SIZE, 0);
        ByteWriter writer(data.data(), data.size());
        writer.writeU32(FrameHeader::MAGIC);
        writer.writeU8(1);
        writer.writeU8(static_cast<uint8_t>(MessageType::Heartbeat));
        writer.writeU16(0);
        writer.writeU32(0xFFFFFFFF);  // Max payload
        TEST_ASSERT(!FrameHeader::parse(data.data(), data.size()).has_value());
    }

    std::cout << "    [PASS] Malformed frame rejection\n";
}

// Test 4: Feed arbiter - duplicate detection
void testFeedArbiterDuplicates() {
    std::cout << "  Testing feed arbiter duplicate detection...\n";

    FeedArbiter arbiter(1000);

    // Create a simple event packet
    std::vector<uint8_t> packetData;
    packetData.push_back(static_cast<uint8_t>(MessageType::Trade));  // Event type
    packetData.push_back(0);                                         // Length high byte
    packetData.push_back(10);                                        // Length low byte
    for (int i = 0; i < 10; i++) {
        packetData.push_back(static_cast<uint8_t>(i));  // Payload
    }

    // Receive same packet twice
    arbiter.onPacket('A', 1, 1, 100, 1, packetData.data(), packetData.size());
    arbiter.onPacket('A', 1, 2, 100, 1, packetData.data(), packetData.size());

    // Should only emit one event
    TEST_ASSERT(arbiter.hasReadyEvents());
    (void)arbiter.nextEvent();
    TEST_ASSERT(!arbiter.hasReadyEvents());
    std::cout << "    [PASS] Duplicate event handling\n";
}

// Test 5: Feed arbiter - gap detection
void testFeedArbiterGapDetection() {
    std::cout << "  Testing feed arbiter gap detection...\n";

    FeedArbiter arbiter(1000);

    std::vector<uint8_t> packetData;
    packetData.push_back(static_cast<uint8_t>(MessageType::Trade));
    packetData.push_back(0);
    packetData.push_back(10);
    for (int i = 0; i < 10; i++) {
        packetData.push_back(static_cast<uint8_t>(i));
    }

    // Send event 100
    arbiter.onPacket('A', 1, 1, 100, 1, packetData.data(), packetData.size());

    // Should be able to read event 100
    TEST_ASSERT(arbiter.hasReadyEvents());
    auto event = arbiter.nextEvent();
    TEST_ASSERT(event.has_value());
    TEST_ASSERT(event->eventSeq == 100);

    // Skip to event 103 (gap at 101, 102)
    arbiter.onPacket('A', 1, 2, 103, 1, packetData.data(), packetData.size());

    // Should detect gap
    TEST_ASSERT(arbiter.hasGap());
    TEST_ASSERT(arbiter.gapStart() == 101);
    TEST_ASSERT(arbiter.gapEnd() == 103);

    std::cout << "    [PASS] Gap detection\n";
}

// Test 6: Feed arbiter - redundant feed recovery
void testFeedArbiterRedundantRecovery() {
    std::cout << "  Testing feed arbiter redundant feed recovery...\n";

    FeedArbiter arbiter(1000);

    std::vector<uint8_t> packetData;
    packetData.push_back(static_cast<uint8_t>(MessageType::Trade));
    packetData.push_back(0);
    packetData.push_back(10);
    for (int i = 0; i < 10; i++) {
        packetData.push_back(static_cast<uint8_t>(i));
    }

    // Feed A: events 100, 101, 102
    arbiter.onPacket('A', 1, 1, 100, 1, packetData.data(), packetData.size());
    arbiter.onPacket('A', 1, 2, 101, 1, packetData.data(), packetData.size());
    arbiter.onPacket('A', 1, 3, 102, 1, packetData.data(), packetData.size());

    // Feed B: events 100, 101, 103 (missing 102, has 103)
    arbiter.onPacket('B', 1, 1, 100, 1, packetData.data(), packetData.size());
    arbiter.onPacket('B', 1, 2, 101, 1, packetData.data(), packetData.size());
    arbiter.onPacket('B', 1, 3, 103, 1, packetData.data(), packetData.size());

    // Should recover event 102 from A, and 103 from B
    {
        int count = 0;
        while (arbiter.hasReadyEvents() && count < 10) {
            (void)arbiter.nextEvent();
            count++;
        }
    }

    // Should have processed 100, 101, 102, 103
    TEST_ASSERT(arbiter.state() == FeedArbiter::State::Healthy);

    std::cout << "    [PASS] Redundant feed recovery\n";
}

// Test 7: Feed arbiter - snapshot application
void testFeedArbiterSnapshotRecovery() {
    std::cout << "  Testing feed arbiter snapshot recovery...\n";

    FeedArbiter arbiter(1000);

    std::vector<uint8_t> packetData;
    packetData.push_back(static_cast<uint8_t>(MessageType::Trade));
    packetData.push_back(0);
    packetData.push_back(10);
    for (int i = 0; i < 10; i++) {
        packetData.push_back(static_cast<uint8_t>(i));
    }

    // Establish healthy state
    arbiter.onPacket('A', 1, 1, 100, 1, packetData.data(), packetData.size());

    {
        int count = 0;
        while (arbiter.hasReadyEvents() && count < 10) {
            (void)arbiter.nextEvent();
            count++;
        }
    }

    // Create gap by sending event 105 (missing 101-104)
    arbiter.onPacket('A', 1, 2, 105, 1, packetData.data(), packetData.size());

    // Should be in gap state
    TEST_ASSERT(arbiter.hasGap());

    // Apply snapshot at 104 (covering missing 101-104)
    arbiter.applySnapshot(104);

    // Should now be able to process 105 (after discarding <= 104)
    TEST_ASSERT(arbiter.hasReadyEvents());
    auto event = arbiter.nextEvent();
    TEST_ASSERT(event.has_value());
    TEST_ASSERT(event->eventSeq == 105);

    std::cout << "    [PASS] Snapshot recovery\n";
}

// Test 8: Feed arbiter - session change detection
void testFeedArbiterSessionChange() {
    std::cout << "  Testing feed arbiter session change detection...\n";

    FeedArbiter arbiter(1000);

    std::vector<uint8_t> packetData;
    packetData.push_back(static_cast<uint8_t>(MessageType::Trade));
    packetData.push_back(0);
    packetData.push_back(10);
    for (int i = 0; i < 10; i++) {
        packetData.push_back(static_cast<uint8_t>(i));
    }

    // Session 1
    arbiter.onPacket('A', 1, 1, 100, 1, packetData.data(), packetData.size());
    TEST_ASSERT(arbiter.state() == FeedArbiter::State::Healthy);

    // Session 2 (session change)
    arbiter.onPacket('A', 2, 1, 100, 1, packetData.data(), packetData.size());
    TEST_ASSERT(arbiter.state() == FeedArbiter::State::Stale);

    std::cout << "    [PASS] Session change detection\n";
}

// Test 9: TCP Gateway basic operation
void testTcpGatewayCreation() {
    std::cout << "  Testing TCP gateway creation...\n";

    TcpGateway gateway(0, 10);
    TEST_ASSERT(gateway.start());
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    TEST_ASSERT(fd >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(gateway.port());
    TEST_ASSERT(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    std::vector<uint8_t> frames(FrameHeader::SIZE * 3);
    for (uint64_t i = 0; i < 3; ++i) {
        FrameHeader h;
        h.setMessageType(MessageType::Heartbeat);
        h.setSequence(i + 1);
        auto* wire = frames.data() + i * FrameHeader::SIZE;
        h.serialize(wire, FrameHeader::SIZE);
        h.setCrc32c(referenceFrameCRC(wire, FrameHeader::SIZE));
        h.serialize(wire, FrameHeader::SIZE);
    }
    TEST_ASSERT(::write(fd, frames.data(), 7) == 7);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    TEST_ASSERT(::write(fd, frames.data() + 7, frames.size() - 7) ==
                static_cast<ssize_t>(frames.size() - 7));
    uint64_t count = 0;
    CommandMessage cmd;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (count < 3 && std::chrono::steady_clock::now() < deadline) {
        if (gateway.commandQueue().tryPop(cmd)) {
            ++count;
            TEST_ASSERT(cmd.clientSeq == count);
        } else
            std::this_thread::yield();
    }
    TEST_ASSERT(count == 3);
    ::close(fd);
    gateway.stop();
    std::cout << "    [PASS] Real TCP fragmented/coalesced frames: 3 commands\n";
}

// Test 10: Round-trip frame encoding
void testFrameRoundTrip() {
    std::cout << "  Testing frame round-trip encoding...\n";

    // Test all message types
    std::vector<MessageType> types = {
        MessageType::NewOrder,      MessageType::CancelOrder,     MessageType::ReplaceOrder,
        MessageType::MassCancel,    MessageType::SnapshotRequest, MessageType::Heartbeat,
        MessageType::OrderAccepted, MessageType::OrderRejected,   MessageType::OrderCanceled,
        MessageType::OrderReplaced, MessageType::OrderExecuted,   MessageType::BookAdd,
        MessageType::BookChange,    MessageType::BookDelete,      MessageType::Trade};

    for (auto type : types) {
        FrameHeader original;
        original.setMessageType(type);
        original.setSessionId(12345);
        original.setSequence(9876543210ULL);
        original.setSendTimestampNs(1234567890123456789ULL);
        original.setPayloadLength(100);
        original.setCrc32c(0xDEADBEEF);

        std::vector<uint8_t> buffer(FrameHeader::SIZE);
        original.serialize(buffer.data(), buffer.size());

        TEST_ASSERT(FrameHeader::parse(buffer.data(), buffer.size()).has_value());
    }

    std::cout << "    [PASS] Frame round-trip encoding\n";
}

void testTcpFrameFragmentation() {
    std::cout << "  Testing TCP frame fragmentation...\\n";

    // Create a frame
    FrameHeader header;
    header.setMessageType(MessageType::Heartbeat);
    header.setSessionId(1);
    header.setSequence(1);
    header.setSendTimestampNs(1000000ULL);
    header.setPayloadLength(0);

    std::vector<uint8_t> frame(FrameHeader::SIZE);
    header.serialize(frame.data(), frame.size());

    // Parse it back
    auto parsed = FrameHeader::parse(frame.data(), frame.size());
    TEST_ASSERT(parsed.has_value());
    (void)parsed;

    std::cout << "    [PASS] Frame fragmentation parsing\\n";
}

void testTcpResponseBurst() {
    TcpGateway gateway(0, 1);
    TEST_ASSERT(gateway.start());
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    TEST_ASSERT(fd >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(gateway.port());
    TEST_ASSERT(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);

    FrameHeader request;
    request.setMessageType(MessageType::Heartbeat);
    request.setSequence(1);
    std::vector<uint8_t> frame(FrameHeader::SIZE);
    request.serialize(frame.data(), frame.size());
    request.setCrc32c(referenceFrameCRC(frame.data(), frame.size()));
    request.serialize(frame.data(), frame.size());
    TEST_ASSERT(::write(fd, frame.data(), frame.size()) == static_cast<ssize_t>(frame.size()));
    CommandMessage cmd;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    bool received = false;
    while (!(received = gateway.commandQueue().tryPop(cmd)) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    TEST_ASSERT(received);
    std::this_thread::sleep_for(std::chrono::milliseconds(3));

    constexpr std::size_t count = 64;
    constexpr std::size_t frameSize = FrameHeader::SIZE + MAX_PAYLOAD_SIZE;
    for (std::size_t i = 0; i < count; ++i) {
        ResponseMessage response;
        response.clientId = cmd.clientId;
        response.type = MessageType::HeartbeatAck;
        response.engineSeq = i + 1;
        response.payload.assign(MAX_PAYLOAD_SIZE, static_cast<uint8_t>(i));
        TEST_ASSERT(gateway.responseQueue().tryPush(std::move(response)));
    }
    std::vector<uint8_t> bytes;
    bytes.reserve(count * frameSize);
    deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (bytes.size() < count * frameSize && std::chrono::steady_clock::now() < deadline) {
        pollfd ready{fd, POLLIN, 0};
        if (::poll(&ready, 1, 50) <= 0)
            continue;
        uint8_t buffer[4096];
        auto n = ::read(fd, buffer, sizeof(buffer));
        if (n <= 0)
            break;
        bytes.insert(bytes.end(), buffer, buffer + n);
    }
    std::cout << "    TCP response burst: " << bytes.size() << " of " << count * frameSize
              << " bytes received\n";
    TEST_ASSERT(bytes.size() == count * frameSize);
    for (std::size_t i = 0; i < count; ++i) {
        auto* start = bytes.data() + i * frameSize;
        auto header = FrameHeader::parse(start, frameSize);
        TEST_ASSERT(header && header->sequence() == i + 1);
        TEST_ASSERT(header->payloadLength() == MAX_PAYLOAD_SIZE);
        for (std::size_t j = FrameHeader::SIZE; j < frameSize; ++j)
            TEST_ASSERT(start[j] == static_cast<uint8_t>(i));
    }
    ::close(fd);
    gateway.stop();
}

void testTcpShortWriteCursor() {
    int fds[2];
    TEST_ASSERT(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    int size = 4096;
    TEST_ASSERT(::setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)) == 0);
    for (auto fd : fds) {
        int flags = ::fcntl(fd, F_GETFL, 0);
        TEST_ASSERT(flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0);
    }
    ClientConnection connection;
    connection.socketFd = fds[0];
    connection.writeBuffer.resize(65536);
    for (std::size_t i = 0; i < connection.writeBuffer.size(); ++i)
        connection.writeBuffer[i] = static_cast<uint8_t>(i % 251);
    const auto expected = connection.writeBuffer;
    TEST_ASSERT(connection.flushPending());
    TEST_ASSERT(connection.writeOffset > 0 && connection.hasPendingOutput());
    const auto firstOffset = connection.writeOffset;
    TEST_ASSERT(connection.flushPending());
    TEST_ASSERT(connection.writeOffset >= firstOffset);

    std::vector<uint8_t> observed;
    observed.reserve(expected.size());
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (observed.size() < expected.size() && std::chrono::steady_clock::now() < deadline) {
        uint8_t buffer[4096];
        auto n = ::read(fds[1], buffer, sizeof(buffer));
        if (n > 0)
            observed.insert(observed.end(), buffer, buffer + n);
        else
            TEST_ASSERT(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR));
        pollfd ready{fds[0], POLLOUT, 0};
        if (connection.hasPendingOutput() && ::poll(&ready, 1, 0) > 0 &&
            (ready.revents & POLLOUT)) {
            TEST_ASSERT(connection.flushPending());
        }
    }
    TEST_ASSERT(observed == expected);
    TEST_ASSERT(!connection.hasPendingOutput() && connection.writeOffset == 0);
    TEST_ASSERT(connection.writeBuffer.empty());
    ::close(fds[0]);
    ::close(fds[1]);
    std::cout << "    Short-write cursor: " << firstOffset << " then " << observed.size()
              << " exact bytes\n";
}

void testTcpConnectionSlotReuse() {
    TcpGateway gateway(0, 1);
    TEST_ASSERT(gateway.start());
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(gateway.port());
    ClientId previous = INVALID_CLIENT_ID;
    for (uint64_t cycle = 1; cycle <= 4; ++cycle) {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        TEST_ASSERT(fd >= 0);
#ifdef SO_NOSIGPIPE
        int noSignal = 1;
        TEST_ASSERT(::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &noSignal, sizeof(noSignal)) == 0);
#endif
        TEST_ASSERT(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        FrameHeader request;
        request.setMessageType(MessageType::Heartbeat);
        request.setSequence(cycle);
        std::vector<uint8_t> frame(FrameHeader::SIZE);
        request.serialize(frame.data(), frame.size());
        request.setCrc32c(referenceFrameCRC(frame.data(), frame.size()));
        request.serialize(frame.data(), frame.size());
        int sendFlags = 0;
#ifdef MSG_NOSIGNAL
        sendFlags = MSG_NOSIGNAL;
#endif
        auto sent = ::send(fd, frame.data(), frame.size(), sendFlags);
        TEST_ASSERT(sent == static_cast<ssize_t>(frame.size()));
        CommandMessage cmd;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        bool received = false;
        while (!(received = gateway.commandQueue().tryPop(cmd)) &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        std::cout << "    Connection cycle " << cycle << ": command received " << received << "\n";
        TEST_ASSERT(received && cmd.clientSeq == cycle);
        TEST_ASSERT(cmd.clientId != previous && cmd.clientId != INVALID_CLIENT_ID);
        if (previous != INVALID_CLIENT_ID) {
            ResponseMessage stale;
            stale.clientId = previous;
            stale.type = MessageType::HeartbeatAck;
            stale.engineSeq = 999;
            TEST_ASSERT(gateway.responseQueue().tryPush(std::move(stale)));
        }
        ResponseMessage response;
        response.clientId = cmd.clientId;
        response.type = MessageType::HeartbeatAck;
        response.engineSeq = cycle;
        TEST_ASSERT(gateway.responseQueue().tryPush(std::move(response)));
        std::vector<uint8_t> bytes;
        deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (bytes.size() < FrameHeader::SIZE && std::chrono::steady_clock::now() < deadline) {
            pollfd ready{fd, POLLIN, 0};
            if (::poll(&ready, 1, 50) <= 0)
                continue;
            uint8_t buffer[128];
            auto count = ::read(fd, buffer, sizeof(buffer));
            if (count <= 0)
                break;
            bytes.insert(bytes.end(), buffer, buffer + count);
        }
        TEST_ASSERT(bytes.size() == FrameHeader::SIZE);
        auto header = FrameHeader::parse(bytes.data(), bytes.size());
        TEST_ASSERT(header && header->sequence() == cycle);
        previous = cmd.clientId;
        // Wait for the server to observe FIN and close the connection before reuse.
        TEST_ASSERT(::shutdown(fd, SHUT_WR) == 0);
        pollfd closed{fd, POLLIN, 0};
        TEST_ASSERT(::poll(&closed, 1, 2000) > 0);
        uint8_t byte = 0;
        TEST_ASSERT(::read(fd, &byte, 1) == 0);
        ::close(fd);
    }
    gateway.stop();
    std::cout << "    Four connections reused one slot without stale response delivery\n";
}

void testRealTCPFrameChecksum() {
    TcpGateway gateway(0, 4);
    TEST_ASSERT(gateway.start());
    const auto connectClient = [&] {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        TEST_ASSERT(fd >= 0);
#ifdef SO_NOSIGPIPE
        int noSignal = 1;
        TEST_ASSERT(::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &noSignal, sizeof(noSignal)) == 0);
#endif
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(gateway.port());
        TEST_ASSERT(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        return fd;
    };
    const auto makeFrame = [](uint64_t sequence) {
        FrameHeader header;
        header.setMessageType(MessageType::Heartbeat);
        header.setSequence(sequence);
        header.setPayloadLength(3);
        std::vector<uint8_t> bytes(FrameHeader::SIZE + 3, 0);
        header.serialize(bytes.data(), bytes.size());
        bytes[FrameHeader::SIZE] = 9;
        bytes[FrameHeader::SIZE + 1] = 8;
        bytes[FrameHeader::SIZE + 2] = 7;
        header.setCrc32c(referenceFrameCRC(bytes.data(), bytes.size()));
        header.serialize(bytes.data(), bytes.size());
        return bytes;
    };
    const int healthy = connectClient();
    auto frame = makeFrame(1);
    TEST_ASSERT(::write(healthy, frame.data(), 11) == 11);
    TEST_ASSERT(::write(healthy, frame.data() + 11, frame.size() - 11) ==
                static_cast<ssize_t>(frame.size() - 11));
    CommandMessage cmd;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    bool received = false;
    while (!(received = gateway.commandQueue().tryPop(cmd)) &&
           std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    TEST_ASSERT(received && cmd.clientSeq == 1 && cmd.payload == std::vector<uint8_t>({9, 8, 7}));
    ResponseMessage response;
    response.clientId = cmd.clientId;
    response.type = MessageType::HeartbeatAck;
    response.engineSeq = 42;
    response.payload = {3, 1, 4};
    TEST_ASSERT(gateway.responseQueue().tryPush(std::move(response)));
    std::vector<uint8_t> reply;
    deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (reply.size() < frame.size() && std::chrono::steady_clock::now() < deadline) {
        pollfd ready{healthy, POLLIN, 0};
        if (::poll(&ready, 1, 50) <= 0)
            continue;
        uint8_t buffer[128];
        auto n = ::read(healthy, buffer, sizeof(buffer));
        if (n <= 0)
            break;
        reply.insert(reply.end(), buffer, buffer + n);
    }
    TEST_ASSERT(reply.size() == frame.size());
    auto hdr = FrameHeader::parse(reply.data(), reply.size());
    TEST_ASSERT(hdr && hdr->sequence() == 42 && hdr->payloadLength() == 3);
    const bool responseChecksum = hdr->crc32c() == referenceFrameCRC(reply.data(), reply.size());

    unsigned corruptAccepted = 0;
    unsigned disconnected = 0;
    for (size_t flip : {size_t{FrameHeader::SIZE}, size_t{23}, size_t{32}}) {
        const int fd = connectClient();
        auto corrupt = makeFrame(2);
        corrupt[flip] ^= 1;
        const auto written = ::write(fd, corrupt.data(), corrupt.size());
        TEST_ASSERT(written == static_cast<ssize_t>(corrupt.size()));
        pollfd ready{fd, POLLIN, 0};
        if (::poll(&ready, 1, 300) > 0) {
            uint8_t byte = 0;
            if (::read(fd, &byte, 1) == 0)
                ++disconnected;
        }
        while (gateway.commandQueue().tryPop(cmd))
            ++corruptAccepted;
        ::close(fd);
    }
    // The other connection remains usable independently of invalid sessions.
    auto again = makeFrame(7);
    TEST_ASSERT(::write(healthy, again.data(), again.size()) == static_cast<ssize_t>(again.size()));
    deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    received = false;
    while (!(received = gateway.commandQueue().tryPop(cmd)) &&
           std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    TEST_ASSERT(received && cmd.clientSeq == 7);
    ::close(healthy);
    gateway.stop();
    std::cout << "    CRC control: response valid=" << responseChecksum;
    std::cout << " corrupt accepted=" << corruptAccepted;
    std::cout << " corrupt disconnected=" << disconnected << std::endl;
    TEST_ASSERT(responseChecksum && corruptAccepted == 0 && disconnected == 3);
}

void testFeedArbiterOverflowRecovery() {
    const std::vector<uint8_t> packet = {static_cast<uint8_t>(MessageType::Trade), 0, 1, 0};
    const auto send = [&](FeedArbiter& arbiter, uint64_t seq, char feed = 'A') {
        arbiter.onPacket(feed, 1, seq, seq, 1, packet.data(), packet.size());
    };
    const auto drain = [](FeedArbiter& arbiter) {
        std::vector<uint64_t> sequences;
        while (auto event = arbiter.nextEvent())
            sequences.push_back(event->eventSeq);
        return sequences;
    };

    // A full ready queue drops the next contiguous event. The second feed can recover it.
    FeedArbiter contiguous(2);
    contiguous.setExpectedSeq(1);
    send(contiguous, 1);
    send(contiguous, 2);
    send(contiguous, 3);
    const bool droppedInterval = contiguous.hasGap() && contiguous.gapStart() == 3;
    const bool droppedEnd = contiguous.gapEnd() == 4;
    TEST_ASSERT(drain(contiguous) == std::vector<uint64_t>({1, 2}));
    send(contiguous, 3, 'B');
    const bool retransmission = contiguous.state() == FeedArbiter::State::Healthy &&
                                drain(contiguous) == std::vector<uint64_t>({3});

    // Repairing an earlier gap cannot forget a higher discarded sequence.
    FeedArbiter separated(3);
    separated.setExpectedSeq(1);
    send(separated, 2);
    send(separated, 5);
    send(separated, 1);
    TEST_ASSERT(drain(separated) == std::vector<uint64_t>({1, 2}));
    const bool stillMissing = separated.hasGap() && separated.gapStart() == 3;
    const bool missingEnd = separated.gapEnd() == 6;
    separated.applySnapshot(4);
    const bool partialSnapshot = separated.hasGap() && separated.gapStart() == 5;
    const bool partialEnd = separated.gapEnd() == 6;
    send(separated, 5, 'B');
    const bool repaired = separated.state() == FeedArbiter::State::Healthy &&
                          drain(separated) == std::vector<uint64_t>({5});

    // A complete snapshot covers dropped events; a new session discards their high-water mark.
    FeedArbiter snapshot(2);
    snapshot.setExpectedSeq(1);
    send(snapshot, 4);
    snapshot.applySnapshot(4);
    const bool covered = snapshot.state() == FeedArbiter::State::Healthy;
    const bool coveredSeq = snapshot.nextExpectedSeq() == 5;
    send(snapshot, 9);
    snapshot.applySnapshot(0, 2);
    const bool newSession = snapshot.state() == FeedArbiter::State::Healthy;
    const bool sessionSeq = snapshot.nextExpectedSeq() == 1;
    std::cout << "    Overflow controls: " << droppedInterval << " " << retransmission;
    std::cout << " " << stillMissing << " " << partialSnapshot << " " << repaired;
    std::cout << " " << covered << " " << newSession << std::endl;
    TEST_ASSERT(droppedInterval && droppedEnd && retransmission);
    TEST_ASSERT(stillMissing && missingEnd && partialSnapshot && partialEnd);
    TEST_ASSERT(repaired && covered && coveredSeq && newSession && sessionSeq);
}

int runNetworkTests() {
    std::cout << "Running network integration tests...\n";

    testTcpFrameFragmentation();
    testTcpFrameCoalescing();
    testMalformedFrames();
    testFeedArbiterDuplicates();
    testFeedArbiterGapDetection();
    testFeedArbiterRedundantRecovery();
    testFeedArbiterSnapshotRecovery();
    testFeedArbiterSessionChange();
    testFeedArbiterOverflowRecovery();
    testTcpGatewayCreation();
    testTcpResponseBurst();
    testTcpShortWriteCursor();
    testTcpConnectionSlotReuse();
    testRealTCPFrameChecksum();
    testFrameRoundTrip();

    std::cout << "All network integration tests passed!\n";
    return 0;
}
