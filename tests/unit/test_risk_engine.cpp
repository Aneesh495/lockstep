#include <cassert>
#include <iostream>
#include "lockstep/risk/risk_engine.hpp"

namespace {

void testQuantityLimit() {
    lockstep::RiskEngine risk;

    lockstep::RiskLimits limits;
    limits.clientId = 1;
    limits.maxOrderQuantity = 50;
    risk.setClientLimits(1, limits);

    lockstep::InstrumentConfig instr;
    instr.id = 1;
    instr.minPrice = 100;
    instr.maxPrice = 200;
    instr.maxOrdersPerLevel = 100;
    instr.maxPriceLevels = 101;

    auto [ok, reason] = risk.checkNewOrder(1, 1, lockstep::Side::Buy, 150, 100, instr);
    assert(!ok);
    (void)ok;
    assert(reason == lockstep::RejectionReason::MaxOrderQuantityExceeded);

    std::cout << "  [PASS] Risk engine quantity limit\n";
}

void testPositionLimit() {
    lockstep::RiskEngine risk;

    lockstep::RiskLimits limits;
    limits.clientId = 1;
    limits.maxPosition = 100;
    risk.setClientLimits(1, limits);

    lockstep::InstrumentConfig instr;
    instr.id = 1;
    instr.minPrice = 100;
    instr.maxPrice = 200;
    instr.maxOrdersPerLevel = 100;
    instr.maxPriceLevels = 101;

    auto [ok, reason] = risk.checkNewOrder(1, 1, lockstep::Side::Buy, 150, 150, instr);
    assert(!ok);
    (void)ok;
    assert(reason == lockstep::RejectionReason::MaxPositionExceeded);

    std::cout << "  [PASS] Risk engine position limit\n";
}

void testKillSwitch() {
    lockstep::RiskEngine risk;

    lockstep::RiskLimits limits;
    limits.clientId = 1;
    risk.setClientLimits(1, limits);

    lockstep::InstrumentConfig instr;
    instr.id = 1;
    instr.minPrice = 100;
    instr.maxPrice = 200;
    instr.maxOrdersPerLevel = 100;
    instr.maxPriceLevels = 101;

    risk.setKillSwitch(true);

    auto [ok, reason] = risk.checkNewOrder(1, 1, lockstep::Side::Buy, 150, 10, instr);
    assert(!ok);
    (void)ok;
    assert(reason == lockstep::RejectionReason::KillSwitchActive);

    std::cout << "  [PASS] Risk engine kill switch\n";
}

}  // namespace

int runRiskEngineTests() {
    testQuantityLimit();
    testPositionLimit();
    testKillSwitch();
    {
        lockstep::RiskEngine risk;
        lockstep::RiskLimits limits;
        limits.clientId = 1;
        limits.maxPosition = 100;
        risk.setClientLimits(1, limits);
        lockstep::InstrumentConfig instr;
        instr.id = 1;
        instr.minPrice = 100;
        instr.maxPrice = 200;
        risk.reserveOrder(1, 1, lockstep::Side::Buy, 150, 100);
        auto check = risk.checkNewOrder(1, 1, lockstep::Side::Buy, 150, 1, instr);
        assert(!check.first && check.second == lockstep::RejectionReason::MaxPositionExceeded);
        std::cout << "  [PASS] Position risk includes existing open orders\n";
    }

    {
        using namespace lockstep;
        RiskEngine risk;
        RiskLimits limits;
        limits.clientId = 1;
        limits.maxPosition = 100;
        limits.maxOpenQuantity = 150;
        risk.setClientLimits(1, limits);
        InstrumentConfig a;
        a.id = 1;
        a.minPrice = 100;
        a.maxPrice = 200;
        InstrumentConfig b = a;
        b.id = 2;
        risk.reserveOrder(1, 1, Side::Buy, 150, 90);
        auto unrelated = risk.checkNewOrder(1, 2, Side::Buy, 150, 50, b);
        auto same = risk.checkNewOrder(1, 1, Side::Buy, 150, 11, a);
        auto aggregate = risk.checkNewOrder(1, 2, Side::Buy, 150, 61, b);
        risk.reserveOrder(1, 2, Side::Sell, 150, 80);
        auto sellUnrelated = risk.checkNewOrder(1, 1, Side::Sell, 150, 50, a);
        auto sellSame = risk.checkNewOrder(1, 2, Side::Sell, 150, 21, b);
        std::cout << "Instrument exposure: " << unrelated.first << " " << same.first << " "
                  << aggregate.first << " " << sellUnrelated.first << " " << sellSame.first
                  << std::endl;
        assert(unrelated.first && sellUnrelated.first);
        assert(!same.first && same.second == RejectionReason::MaxPositionExceeded);
        assert(!aggregate.first && aggregate.second == RejectionReason::MaxOpenQuantityExceeded);
        assert(!sellSame.first && sellSame.second == RejectionReason::MaxPositionExceeded);
        risk.releaseOrder(1, 1, Side::Buy, 150, 40, false);
        assert(risk.checkNewOrder(1, 1, Side::Buy, 150, 50, a).first);
        risk.onMassCancel(1);
        assert(risk.checkNewOrder(1, 2, Side::Sell, 150, 100, b).first);
    }
    return 0;
}
