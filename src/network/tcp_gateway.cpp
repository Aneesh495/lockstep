#include "lockstep/network/tcp_gateway.hpp"
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <utility>

namespace lockstep {

namespace {
constexpr std::size_t MAX_PENDING_OUTPUT = 65536;
}

bool ClientConnection::flushPending() {
    if (!hasPendingOutput())
        return true;
    int sendFlags = 0;
#ifdef MSG_NOSIGNAL
    sendFlags = MSG_NOSIGNAL;
#endif
    auto n = ::send(socketFd, writeBuffer.data() + writeOffset, writeBuffer.size() - writeOffset,
                    sendFlags);
    if (n > 0) {
        writeOffset += static_cast<std::size_t>(n);
        if (writeOffset == writeBuffer.size()) {
            writeBuffer.clear();
            writeOffset = 0;
        }
        return true;
    }
    return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR);
}

TcpGateway::TcpGateway(std::uint16_t port, std::uint32_t maxClients)
    : port_(port),
      maxClients_(maxClients),
      commandQueue_(maxClients * 100),
      responseQueue_(maxClients * 100) {
    clients_.reserve(maxClients);
}

TcpGateway::~TcpGateway() {
    stop();
}

bool TcpGateway::start() {
    listenFd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd_ < 0) {
        return false;
    }

    int opt = 1;
    setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port_);

    if (bind(listenFd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(listenFd_);
        listenFd_ = -1;
        return false;
    }

    if (listen(listenFd_, 10) < 0) {
        ::close(listenFd_);
        listenFd_ = -1;
        return false;
    }

    socklen_t boundLen = sizeof(addr);
    if (getsockname(listenFd_, reinterpret_cast<sockaddr*>(&addr), &boundLen) != 0) {
        ::close(listenFd_);
        listenFd_ = -1;
        return false;
    }
    port_ = ntohs(addr.sin_port);
    // Set non-blocking
    int flags = fcntl(listenFd_, F_GETFL, 0);
    fcntl(listenFd_, F_SETFL, flags | O_NONBLOCK);

    running_ = true;
    thread_ = std::thread(&TcpGateway::run, this);

    return true;
}

void TcpGateway::stop() {
    running_ = false;

    if (thread_.joinable()) {
        thread_.join();
    }

    if (listenFd_ >= 0) {
        ::close(listenFd_);
        listenFd_ = -1;
    }

    for (auto& client : clients_) {
        if (client.socketFd >= 0) {
            ::close(client.socketFd);
        }
    }
    clients_.clear();
}

void TcpGateway::run() {
    std::vector<pollfd> pollfds;
    std::vector<std::size_t> clientIndices;
    pollfds.reserve(static_cast<std::size_t>(maxClients_) + 1);
    clientIndices.reserve(maxClients_);
    while (running_) {
        // Accept new connections
        acceptClient();

        // Poll existing clients
        pollfds.clear();
        clientIndices.clear();

        pollfds.push_back({listenFd_, POLLIN, 0});

        for (std::size_t c = 0; c < clients_.size(); ++c) {
            if (clients_[c].connected && clients_[c].socketFd >= 0) {
                short events = POLLIN;
                if (clients_[c].hasPendingOutput())
                    events |= POLLOUT;
                pollfds.push_back({clients_[c].socketFd, events, 0});
                clientIndices.push_back(c);
            }
        }

        if (poll(pollfds.data(), static_cast<nfds_t>(pollfds.size()), 10) > 0) {
            // Handle client data
            for (std::size_t i = 1; i < pollfds.size(); ++i) {
                auto& client = clients_[clientIndices[i - 1]];
                if (pollfds[i].revents & (POLLIN | POLLERR | POLLHUP)) {
                    handleClient(client);
                }
                if (client.connected && (pollfds[i].revents & POLLOUT) && !client.flushPending()) {
                    client.connected = false;
                    ::close(client.socketFd);
                    client.socketFd = -1;
                }
            }
        }

        for (auto& client : clients_) {
            if (!client.connected)
                continue;
            while (parseFrame(client)) {
            }
        }
        // Send responses
        ResponseMessage response;
        while (responseQueue_.tryPop(response)) {
            for (auto& client : clients_) {
                if (client.clientId == response.clientId && client.connected) {
                    sendResponse(client, response);
                }
            }
        }
    }
}

void TcpGateway::acceptClient() {
    sockaddr_in clientAddr{};
    socklen_t addrLen = sizeof(clientAddr);

    int clientFd = accept(listenFd_, reinterpret_cast<sockaddr*>(&clientAddr), &addrLen);
    if (clientFd < 0) {
        return;
    }

    auto reusable = clients_.begin();
    while (reusable != clients_.end() && reusable->connected)
        ++reusable;
    if (nextClientId_ == INVALID_CLIENT_ID ||
        (reusable == clients_.end() && clients_.size() >= maxClients_)) {
        ::close(clientFd);
        return;
    }

#ifdef SO_NOSIGPIPE
    int noSignal = 1;
    setsockopt(clientFd, SOL_SOCKET, SO_NOSIGPIPE, &noSignal, sizeof(noSignal));
#endif
    // Set TCP_NODELAY for low latency
    int flag = 1;
    setsockopt(clientFd, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag));

    // Set non-blocking
    int flags = fcntl(clientFd, F_GETFL, 0);
    fcntl(clientFd, F_SETFL, flags | O_NONBLOCK);

    if (reusable == clients_.end()) {
        clients_.emplace_back();
        reusable = clients_.end() - 1;
    }
    auto& client = *reusable;
    client.socketFd = clientFd;
    // A slot is storage, not session identity. Late engine responses retain
    // the old ID and cannot be routed to the next occupant.
    client.clientId = nextClientId_++;
    client.nextClientSeq = 1;
    client.highWaterMark = 0;
    client.connected = true;
    client.readBuffer.clear();
    client.writeBuffer.clear();
    client.writeOffset = 0;
    client.readBuffer.reserve(65536);
    client.writeBuffer.reserve(MAX_PENDING_OUTPUT);
}

void TcpGateway::handleClient(ClientConnection& client) {
    std::uint8_t buffer[4096];

    ssize_t bytesRead = read(client.socketFd, buffer, sizeof(buffer));
    if (bytesRead < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        return;
    if (bytesRead <= 0) {
        client.connected = false;
        ::close(client.socketFd);
        client.socketFd = -1;
        return;
    }

    if (client.readBuffer.size() + static_cast<std::size_t>(bytesRead) > 65536) {
        client.connected = false;
        ::close(client.socketFd);
        client.socketFd = -1;
        return;
    }
    client.readBuffer.insert(client.readBuffer.end(), buffer, buffer + bytesRead);

    // Try to parse complete frames
    while (parseFrame(client)) {
    }
}

bool TcpGateway::parseFrame(ClientConnection& client) {
    if (client.readBuffer.size() < FRAME_HEADER_SIZE) {
        return false;
    }

    auto header = FrameHeader::parse(client.readBuffer.data(), client.readBuffer.size());
    if (!header) {
        client.connected = false;
        ::close(client.socketFd);
        client.socketFd = -1;
        client.readBuffer.clear();
        return false;
    }

    std::size_t totalSize = header->totalSize();
    if (client.readBuffer.size() < totalSize) {
        return false;
    }

    const std::span<const std::uint8_t> headerBytes(client.readBuffer.data(), FRAME_HEADER_SIZE);
    const std::span<const std::uint8_t> payloadBytes(client.readBuffer.data() + FRAME_HEADER_SIZE,
                                                     header->payloadLength());
    if (!header->verifyChecksum(headerBytes, payloadBytes)) {
        client.connected = false;
        ::close(client.socketFd);
        client.socketFd = -1;
        client.readBuffer.clear();
        return false;
    }

    // Extract command
    CommandMessage cmd;
    cmd.clientId = client.clientId;
    cmd.type = header->messageType();
    cmd.timestamp = header->sendTimestampNs();
    cmd.clientSeq = header->sequence();

    if (header->payloadLength() > 0) {
        cmd.payload.assign(
            client.readBuffer.begin() + static_cast<std::ptrdiff_t>(FRAME_HEADER_SIZE),
            client.readBuffer.begin() + static_cast<std::ptrdiff_t>(totalSize));
    }

    // Try to push to queue
    if (!commandQueue_.tryPush(cmd)) {
        return false;  // Keep the complete frame for the next queue-drain opportunity.
    }

    // Remove processed bytes
    client.readBuffer.erase(client.readBuffer.begin(),
                            client.readBuffer.begin() + static_cast<std::ptrdiff_t>(totalSize));

    return true;
}

void TcpGateway::sendResponse(ClientConnection& client, const ResponseMessage& response) {
    FrameHeader header;
    header.setMessageType(response.type);
    header.setSessionId(1);  // TODO: session management
    header.setSequence(response.engineSeq);
    header.setSendTimestampNs(0);
    header.setPayloadLength(static_cast<std::uint32_t>(response.payload.size()));

    const auto frameSize = FRAME_HEADER_SIZE + response.payload.size();
    const bool wasEmpty = !client.hasPendingOutput();
    const auto pending = client.writeBuffer.size() - client.writeOffset;
    if (response.payload.size() > MAX_PAYLOAD_SIZE || frameSize > MAX_PENDING_OUTPUT - pending) {
        client.connected = false;
        ::close(client.socketFd);
        client.socketFd = -1;
        return;
    }
    // Reclaim consumed storage only when an append needs it, not after every short write.
    if (frameSize > MAX_PENDING_OUTPUT - client.writeBuffer.size()) {
        const auto offset = static_cast<std::ptrdiff_t>(client.writeOffset);
        client.writeBuffer.erase(client.writeBuffer.begin(), client.writeBuffer.begin() + offset);
        client.writeOffset = 0;
    }
    const auto offset = client.writeBuffer.size();
    client.writeBuffer.resize(offset + frameSize);
    auto* destination = client.writeBuffer.data() + offset;
    header.serialize(destination, frameSize);
    std::copy(response.payload.begin(), response.payload.end(), destination + FRAME_HEADER_SIZE);
    const std::span<const std::uint8_t> headerBytes(destination, FRAME_HEADER_SIZE);
    header.setCrc32c(*FrameHeader::wireChecksum(headerBytes, response.payload));
    header.serialize(destination, frameSize);

    // A new burst gets one immediate nonblocking attempt. Once backpressured,
    // only the POLLOUT path retries; the bounded queue protects slow readers.
    if (wasEmpty && !client.flushPending()) {
        client.connected = false;
        ::close(client.socketFd);
        client.socketFd = -1;
    }
}

}  // namespace lockstep
