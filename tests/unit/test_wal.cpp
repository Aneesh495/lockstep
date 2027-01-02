#include <array>
#include <cstdlib>
#include <stdexcept>
#include "lockstep/persistence/wal.hpp"
#include "lockstep/protocol/codec.hpp"

#define TEST_ASSERT(cond)                                                                       \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::cerr << "Assertion failed: " << #cond << " at " << __FILE__ << ":" << __LINE__ \
                      << "\n";                                                                  \
            std::abort();                                                                       \
        }                                                                                       \
    } while (0)
#include <filesystem>
#include <fstream>
#include <iostream>

namespace {

void testWalWriterAndReaderLifecycle() {
    std::string path = "/tmp/lockstep_unit_wal.wal";
    std::filesystem::remove(path);

    // 1. Write records
    {
        lockstep::WalWriter writer(path);
        TEST_ASSERT(writer.isOpen());
        TEST_ASSERT(writer.position() == 0);

        lockstep::NewOrderPayload nop{};
        nop.clientId = 10;
        nop.orderId = 100;
        nop.instrumentId = 1;
        nop.price = 500;
        nop.quantity = 25;
        TEST_ASSERT(writer.appendNewOrder(1, 1000, nop));
        TEST_ASSERT(writer.position() > 0);

        lockstep::CancelOrderPayload cop{};
        cop.clientId = 10;
        cop.orderId = 100;
        TEST_ASSERT(writer.appendCancelOrder(2, 2000, cop));

        TEST_ASSERT(writer.sync());
        writer.close();
    }

    // 2. Read records
    {
        lockstep::WalReader reader(path);
        TEST_ASSERT(reader.isOpen());
        TEST_ASSERT(reader.size() > 0);

        lockstep::WalRecord r1;
        TEST_ASSERT(reader.readRecord(r1) == lockstep::WalStatus::Ok);
        TEST_ASSERT(r1.commandSeq == 1);
        TEST_ASSERT(r1.timestamp == 1000);
        TEST_ASSERT(r1.recordKind == static_cast<uint8_t>(lockstep::MessageType::NewOrder));

        lockstep::WalRecord r2;
        TEST_ASSERT(reader.readRecord(r2) == lockstep::WalStatus::Ok);
        TEST_ASSERT(r2.commandSeq == 2);
        TEST_ASSERT(r2.timestamp == 2000);
        TEST_ASSERT(r2.recordKind == static_cast<uint8_t>(lockstep::MessageType::CancelOrder));

        lockstep::WalRecord r3;
        TEST_ASSERT(reader.readRecord(r3) == lockstep::WalStatus::CleanEof);

        // Seek back to start
        TEST_ASSERT(reader.seek(0));
        TEST_ASSERT(reader.readRecord(r1) == lockstep::WalStatus::Ok);
        TEST_ASSERT(r1.commandSeq == 1);
    }

    std::filesystem::remove(path);
    std::cout << "  [PASS] WAL writer and reader lifecycle\n";
}

void testWalEmptyFile() {
    std::string path = "/tmp/lockstep_empty_wal.wal";
    std::filesystem::remove(path);

    {
        lockstep::WalWriter writer(path);
        writer.close();
    }

    lockstep::WalReader reader(path);
    TEST_ASSERT(reader.isOpen());
    lockstep::WalRecord rec;
    TEST_ASSERT(reader.readRecord(rec) == lockstep::WalStatus::CleanEof);

    std::filesystem::remove(path);
    std::cout << "  [PASS] WAL empty file read\n";
}

void testRejectedNullPayloadDoesNotAppend() {
    std::string path = "/tmp/lockstep_null_payload.wal";
    std::filesystem::remove(path);
    {
        lockstep::WalWriter writer(path);
        TEST_ASSERT(writer.isOpen());
        const auto kind = static_cast<std::uint8_t>(lockstep::MessageType::CancelOrder);
        TEST_ASSERT(!writer.append(1, 100, nullptr, sizeof(lockstep::CancelOrderPayload), kind));
        TEST_ASSERT(writer.position() == 0);
        TEST_ASSERT(std::filesystem::file_size(path) == 0);
        lockstep::CancelOrderPayload valid{};
        TEST_ASSERT(writer.appendCancelOrder(2, 200, valid));
        TEST_ASSERT(writer.sync());
    }
    {
        lockstep::WalReader reader(path);
        lockstep::WalRecord record;
        TEST_ASSERT(reader.readRecord(record) == lockstep::WalStatus::Ok);
        TEST_ASSERT(record.commandSeq == 2);
        TEST_ASSERT(reader.readRecord(record) == lockstep::WalStatus::CleanEof);
    }
    std::filesystem::remove(path);
}

void testReturningInterruptionClosesWriter() {
    std::string path = "/tmp/lockstep_returned_hook.wal";
    std::filesystem::remove(path);
    std::uint64_t prefix = 0;
    {
        lockstep::WalWriter writer(path);
        lockstep::CancelOrderPayload valid{};
        TEST_ASSERT(writer.appendCancelOrder(1, 100, valid));
        prefix = writer.position();
        bool interrupted = false;
        writer.setInterruptionHook([&] { interrupted = true; });
        TEST_ASSERT(!writer.appendCancelOrder(2, 200, valid));
        TEST_ASSERT(interrupted);
        TEST_ASSERT(!writer.isOpen());
        TEST_ASSERT(writer.position() == prefix);
        const auto tailSize = std::filesystem::file_size(path);
        TEST_ASSERT(tailSize > prefix);
        writer.setInterruptionHook({});
        TEST_ASSERT(!writer.appendCancelOrder(3, 300, valid));
        TEST_ASSERT(!writer.sync());
        TEST_ASSERT(std::filesystem::file_size(path) == tailSize);
    }
    {
        lockstep::WalReader reader(path);
        lockstep::WalRecord record;
        TEST_ASSERT(reader.readRecord(record) == lockstep::WalStatus::Ok);
        TEST_ASSERT(record.commandSeq == 1);
        TEST_ASSERT(reader.readRecord(record) == lockstep::WalStatus::IncompleteTail);
        TEST_ASSERT(reader.position() == prefix);
    }
    std::filesystem::remove(path);
}

void testThrowingInterruptionClosesWriter() {
    std::string path = "/tmp/lockstep_throwing_hook.wal";
    std::filesystem::remove(path);
    std::uint64_t prefix = 0;
    {
        lockstep::WalWriter writer(path);
        lockstep::CancelOrderPayload valid{};
        TEST_ASSERT(writer.appendCancelOrder(1, 100, valid));
        prefix = writer.position();
        bool interrupted = false;
        writer.setInterruptionHook([&] {
            interrupted = true;
            throw std::runtime_error("interrupted");
        });
        bool caught = false;
        try {
            (void)writer.appendCancelOrder(2, 200, valid);
        } catch (const std::runtime_error& ex) {
            caught = std::string(ex.what()) == "interrupted";
        }
        TEST_ASSERT(caught);
        TEST_ASSERT(interrupted);
        TEST_ASSERT(!writer.isOpen());
        TEST_ASSERT(writer.position() == prefix);
        const auto tailSize = std::filesystem::file_size(path);
        TEST_ASSERT(tailSize > prefix);
        writer.setInterruptionHook({});
        TEST_ASSERT(!writer.appendCancelOrder(3, 300, valid));
        TEST_ASSERT(!writer.sync());
        TEST_ASSERT(std::filesystem::file_size(path) == tailSize);
    }
    {
        lockstep::WalReader reader(path);
        lockstep::WalRecord record;
        TEST_ASSERT(reader.readRecord(record) == lockstep::WalStatus::Ok);
        TEST_ASSERT(record.commandSeq == 1);
        TEST_ASSERT(reader.readRecord(record) == lockstep::WalStatus::IncompleteTail);
        TEST_ASSERT(reader.position() == prefix);
    }
    std::filesystem::remove(path);
}

void testReopenedWriterRejectsUnvalidatedTail() {
    const std::string path = "/tmp/lockstep_reopen_tail.wal";
    std::filesystem::remove(path);
    std::uint64_t validPrefix = 0;
    lockstep::CancelOrderPayload command{};
    {
        lockstep::WalWriter writer(path);
        TEST_ASSERT(writer.appendCancelOrder(1, 10, command));
        TEST_ASSERT(writer.sync());
        validPrefix = writer.position();
        writer.setInterruptionHook([] {});
        TEST_ASSERT(!writer.appendCancelOrder(2, 20, command));
    }
    const auto tornSize = std::filesystem::file_size(path);
    TEST_ASSERT(tornSize > validPrefix);
    {
        lockstep::WalWriter reopened(path);
        TEST_ASSERT(!reopened.isOpen());
        TEST_ASSERT(!reopened.appendCancelOrder(3, 30, command));
        TEST_ASSERT(std::filesystem::file_size(path) == tornSize);
    }
    // Recovery, not writer construction, decides whether a tail may be
    // truncated. After an explicit validated-prefix repair, append works.
    std::filesystem::resize_file(path, validPrefix);
    {
        lockstep::WalWriter repaired(path);
        TEST_ASSERT(repaired.isOpen());
        TEST_ASSERT(repaired.position() == validPrefix);
        TEST_ASSERT(repaired.appendCancelOrder(2, 20, command));
        TEST_ASSERT(repaired.sync());
    }
    {
        lockstep::WalReader reader(path);
        lockstep::WalRecord record;
        TEST_ASSERT(reader.readRecord(record) == lockstep::WalStatus::Ok);
        TEST_ASSERT(record.commandSeq == 1);
        TEST_ASSERT(reader.readRecord(record) == lockstep::WalStatus::Ok);
        TEST_ASSERT(record.commandSeq == 2);
        TEST_ASSERT(reader.readRecord(record) == lockstep::WalStatus::CleanEof);
    }
    // A complete, corrupted record is never a repairable incomplete tail.
    {
        std::fstream stream(path, std::ios::in | std::ios::out | std::ios::binary);
        stream.seekg(static_cast<std::streamoff>(validPrefix - 1));
        char value = 0;
        stream.read(&value, 1);
        stream.seekp(static_cast<std::streamoff>(validPrefix - 1));
        value = static_cast<char>(static_cast<unsigned char>(value) ^ 1U);
        stream.write(&value, 1);
    }
    const auto corruptSize = std::filesystem::file_size(path);
    {
        lockstep::WalWriter corrupt(path);
        TEST_ASSERT(!corrupt.isOpen());
        TEST_ASSERT(!corrupt.appendCancelOrder(3, 30, command));
        TEST_ASSERT(std::filesystem::file_size(path) == corruptSize);
    }
    std::filesystem::remove(path);
}

void testWriterRejectsUnreadableRecordShapes() {
    std::string path = "/tmp/lockstep_invalid_wal_shape.wal";
    std::filesystem::remove(path);
    const auto cancel = static_cast<std::uint8_t>(lockstep::MessageType::CancelOrder);
    constexpr auto framedSize = sizeof(lockstep::CancelOrderPayload) + lockstep::FRAME_HEADER_SIZE;
    std::array<std::uint8_t, framedSize> bytes{};
    {
        lockstep::WalWriter writer(path);
        TEST_ASSERT(writer.isOpen());
        TEST_ASSERT(!writer.append(1, 10, bytes.data(), 1, cancel));
        TEST_ASSERT(!writer.append(2, 20, bytes.data(), sizeof(lockstep::CancelOrderPayload), 255));
        TEST_ASSERT(!writer.append(3, 30, bytes.data(), bytes.size() - 1, cancel));
        TEST_ASSERT(!writer.append(4, 40, nullptr, 0, cancel));
        TEST_ASSERT(writer.position() == 0);
        TEST_ASSERT(std::filesystem::file_size(path) == 0);
        lockstep::CancelOrderPayload valid{};
        TEST_ASSERT(writer.appendCancelOrder(5, 50, valid));
        // The raw append interface also supports the legacy frame-sized representation.
        TEST_ASSERT(writer.append(6, 60, bytes.data(), bytes.size(), cancel));
        TEST_ASSERT(writer.sync());
    }
    {
        lockstep::WalReader reader(path);
        lockstep::WalRecord record;
        TEST_ASSERT(reader.readRecord(record) == lockstep::WalStatus::Ok);
        TEST_ASSERT(record.commandSeq == 5);
        TEST_ASSERT(reader.readRecord(record) == lockstep::WalStatus::Ok);
        TEST_ASSERT(record.commandSeq == 6);
        TEST_ASSERT(record.payload.size() == bytes.size());
        TEST_ASSERT(reader.readRecord(record) == lockstep::WalStatus::CleanEof);
    }
    std::filesystem::remove(path);
}

void testDurableBatchSyncAndPreflight() {
    const std::string path = "/tmp/lockstep_durable_batch.wal";
    std::filesystem::remove(path);
    std::vector<lockstep::WalRecord> records;
    for (std::uint64_t seq = 1; seq <= 64; ++seq) {
        lockstep::CancelOrderPayload command{};
        command.clientId = 1;
        command.orderId = seq;
        command.clientSeq = seq;
        lockstep::WalRecord record;
        record.commandSeq = seq;
        record.timestamp = seq;
        record.recordKind = static_cast<std::uint8_t>(lockstep::MessageType::CancelOrder);
        record.payload.resize(sizeof(command));
        TEST_ASSERT(lockstep::Codec::encodeCancelOrder(command, record.payload.data(),
                                                       record.payload.size()) == sizeof(command));
        records.push_back(std::move(record));
    }
    {
        lockstep::WalWriter writer(path);
        TEST_ASSERT(writer.isOpen());
        TEST_ASSERT(writer.appendBatch({}));
        TEST_ASSERT(writer.successfulSyncCount() == 0);
        auto invalid = records;
        invalid.back().payload.pop_back();
        TEST_ASSERT(!writer.appendBatch(invalid));
        TEST_ASSERT(writer.position() == 0 && writer.successfulSyncCount() == 0);
        invalid = records;
        ++invalid.back().commandSeq;
        TEST_ASSERT(!writer.appendBatch(invalid));
        TEST_ASSERT(writer.position() == 0);
        TEST_ASSERT(writer.appendBatch(records));
        TEST_ASSERT(writer.successfulSyncCount() == 1);
        writer.setInterruptionHook([] {});
        records.front().commandSeq = 65;
        records.resize(1);
        TEST_ASSERT(!writer.appendBatch(records));
        TEST_ASSERT(!writer.isOpen() && writer.successfulSyncCount() == 1);
    }
    lockstep::WalReader reader(path);
    for (std::uint64_t seq = 1; seq <= 64; ++seq) {
        lockstep::WalRecord record;
        TEST_ASSERT(reader.readRecord(record) == lockstep::WalStatus::Ok);
        TEST_ASSERT(record.commandSeq == seq && record.timestamp == seq);
        const auto* data = record.payload.data();
        const auto command = lockstep::Codec::decodeCancelOrder(data, record.payload.size());
        TEST_ASSERT(command && command->orderId == seq && command->clientSeq == seq);
    }
    lockstep::WalRecord tail;
    TEST_ASSERT(reader.readRecord(tail) == lockstep::WalStatus::IncompleteTail);
    reader.close();
    std::filesystem::remove(path);
    std::cout << "  [PASS] Durable batch: 64 ordered records, one successful sync, failed tail\n";
}

}  // namespace

int runWalTests() {
    testWalWriterAndReaderLifecycle();
    testWalEmptyFile();
    testRejectedNullPayloadDoesNotAppend();
    testReturningInterruptionClosesWriter();
    testThrowingInterruptionClosesWriter();
    testReopenedWriterRejectsUnvalidatedTail();
    testWriterRejectsUnreadableRecordShapes();
    testDurableBatchSyncAndPreflight();
    return 0;
}
