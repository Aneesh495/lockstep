#include <array>
#include <cassert>
#include <filesystem>
#include <iostream>
#include <unistd.h>
#include "lockstep/metrics/allocation_counter.hpp"
#include "lockstep/persistence/wal.hpp"
#include "lockstep/protocol/codec.hpp"

namespace {

void exercise(std::uint64_t count) {
    const auto path = std::filesystem::temp_directory_path() /
                      ("lockstep-wal-alloc-" + std::to_string(getpid()));
    std::filesystem::remove(path);
    lockstep::NewOrderPayload add{};
    add.clientId = 17;
    add.orderId = 101;
    add.instrumentId = 1;
    add.price = 250;
    add.quantity = 20;
    lockstep::CancelOrderPayload cancel{};
    cancel.clientId = 17;
    cancel.orderId = 101;
    lockstep::ReplaceOrderPayload replace{};
    replace.clientId = 17;
    replace.oldOrderId = 101;
    replace.newOrderId = 102;
    replace.newPrice = 251;
    replace.newQuantity = 12;
    lockstep::MassCancelPayload mass{};
    mass.clientId = 17;

    std::uint64_t allocations = 0;
    {
        lockstep::WalWriter writer(path.string());
        assert(writer.isOpen());
        lockstep::ScopeAllocationCounter scope;
        for (std::uint64_t seq = 0; seq < count; ++seq) {
            switch (seq % 4) {
                case 0:
                    assert(writer.appendNewOrder(seq, seq + 100, add));
                    break;
                case 1:
                    assert(writer.appendCancelOrder(seq, seq + 100, cancel));
                    break;
                case 2:
                    assert(writer.appendReplaceOrder(seq, seq + 100, replace));
                    break;
                default:
                    assert(writer.appendMassCancel(seq, seq + 100, mass));
                    break;
            }
        }
        allocations = scope.allocations();
        assert(writer.sync());
        assert(writer.position() == std::filesystem::file_size(path));
    }
    {
        lockstep::WalReader reader(path.string());
        for (std::uint64_t seq = 0; seq < count; ++seq) {
            lockstep::WalRecord record;
            assert(reader.readRecord(record) == lockstep::WalStatus::Ok);
            assert(record.commandSeq == seq && record.timestamp == seq + 100);
            std::array<std::uint8_t, lockstep::WAL_MAX_PAYLOAD> expected{};
            std::size_t length = 0;
            lockstep::MessageType kind{};
            switch (seq % 4) {
                case 0:
                    length = lockstep::Codec::encodeNewOrder(add, expected.data(), expected.size());
                    kind = lockstep::MessageType::NewOrder;
                    break;
                case 1:
                    length = lockstep::Codec::encodeCancelOrder(cancel, expected.data(),
                                                               expected.size());
                    kind = lockstep::MessageType::CancelOrder;
                    break;
                case 2:
                    length = lockstep::Codec::encodeReplaceOrder(replace, expected.data(),
                                                                expected.size());
                    kind = lockstep::MessageType::ReplaceOrder;
                    break;
                default:
                    length = lockstep::Codec::encodeMassCancel(mass, expected.data(),
                                                               expected.size());
                    kind = lockstep::MessageType::MassCancel;
                    break;
            }
            assert(record.recordKind == static_cast<std::uint8_t>(kind));
            assert(record.payload.size() == length);
            for (std::size_t i = 0; i < length; ++i) {
                assert(record.payload[i] == expected[i]);
            }
        }
        lockstep::WalRecord last;
        assert(reader.readRecord(last) == lockstep::WalStatus::CleanEof);
    }
    std::filesystem::remove(path);
    std::cout << "WAL typed records=" << count << " append allocations=" << allocations
              << std::endl;
    assert(allocations == 0);
}

}  // namespace

int main() {
    exercise(4);
    exercise(4096);
}
