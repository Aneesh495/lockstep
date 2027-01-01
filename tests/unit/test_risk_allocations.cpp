#include <array>
#include <cassert>
#include <iostream>
#include "lockstep/metrics/allocation_counter.hpp"
#include "lockstep/risk/risk_engine.hpp"

int main() {
    using namespace lockstep;
    RiskEngine risk;
    RiskLimits limits;
    limits.clientId = 7;
    limits.maxPosition = 100;
    risk.setClientLimits(7, limits);
    std::array<InstrumentConfig, 4> instruments{};
    for (std::size_t i = 0; i < instruments.size(); ++i) {
        instruments[i].id = static_cast<InstrumentId>(i + 1);
        instruments[i].minPrice = 100;
        instruments[i].maxPrice = 200;
        risk.reserveOrder(7, instruments[i].id, Side::Buy, 150, 1);
        risk.releaseOrder(7, instruments[i].id, Side::Buy, 150, 1);
    }
    // Confirm the global allocation hook is connected before measuring.
    const auto before = AllocationCounter::total();
    auto* probe = new volatile int[16];
    probe[0] = 42;
    assert(probe[0] == 42);
    assert(AllocationCounter::total() > before);
    delete[] probe;
    ScopeAllocationCounter scope;
    for (std::uint64_t i = 0; i < 4096; ++i) {
        const auto& instrument = instruments[i % instruments.size()];
        const auto side = (i % 2 == 0) ? Side::Buy : Side::Sell;
        assert(risk.checkNewOrder(7, instrument.id, side, 150, 100, instrument).first);
        risk.reserveOrder(7, instrument.id, side, 150, 100);
        const auto blocked = risk.checkNewOrder(7, instrument.id, side, 150, 1, instrument);
        assert(!blocked.first && blocked.second == RejectionReason::MaxPositionExceeded);
        if (i % 7 == 0)
            risk.onMassCancel(7);
        else
            risk.releaseOrder(7, instrument.id, side, 150, 100);
        assert(risk.checkNewOrder(7, instrument.id, side, 150, 100, instrument).first);
    }
    const auto allocations = scope.allocations();
    std::cout << "Warmed risk reserve/release cycles=4096 allocations=" << allocations << std::endl;
    assert(allocations == 0);
    std::string error;
    assert(risk.checkInvariants(error));

    // The warm cache must not cap live exposure or grow without bound.
    for (InstrumentId i = 100; i < 196; ++i)
        risk.reserveOrder(7, i, Side::Buy, 150, 1);
    assert(risk.getClientState(7)->openOrderCount == 96);
    assert(risk.checkInvariants(error));
    for (InstrumentId i = 100; i < 196; ++i)
        risk.releaseOrder(7, i, Side::Buy, 150, 1);
    assert(risk.getClientState(7)->openByInstrument.size() <= 64);
    assert(risk.checkInvariants(error));
    for (InstrumentId i = 100; i < 196; ++i)
        risk.reserveOrder(7, i, Side::Sell, 150, 1);
    risk.onMassCancel(7);
    assert(risk.getClientState(7)->openByInstrument.size() <= 64);
    assert(risk.checkInvariants(error));
}
