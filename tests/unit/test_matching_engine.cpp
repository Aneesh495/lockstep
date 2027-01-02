#include <cassert>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <utility>
#include "lockstep/engine/matching_engine.hpp"
#include "lockstep/network/client_book.hpp"

namespace {

lockstep::MatchingEngine::Config makeTestConfig() {
    lockstep::MatchingEngine::Config config;

    lockstep::InstrumentConfig instr;
    instr.id = 1;
    instr.minPrice = 100;
    instr.maxPrice = 200;
    instr.tickSize = 1;
    instr.maxOrdersPerLevel = 100;  // Reasonable for tests
    instr.maxPriceLevels = 101;     // 101 levels for 100-200 range

    config.instruments.push_back(instr);
    config.useReferenceBook = true;

    return config;
}

void testNewOrder() {
    auto config = makeTestConfig();
    lockstep::MatchingEngine engine(config);

    lockstep::Order order;
    order.clientId = 1;
    order.orderId = 1;
    order.instrumentId = 1;
    order.side = lockstep::Side::Buy;
    order.price = 150;
    order.quantity = 100;

    auto result = engine.newOrder(order);
    assert(result.success);
    assert(engine.totalOrderCount() == 1);

    std::cout << "  [PASS] Matching engine new order\n";
}

void testSequencing() {
    auto config = makeTestConfig();
    lockstep::MatchingEngine engine(config);

    lockstep::Order order;
    order.clientId = 1;
    order.instrumentId = 1;
    order.side = lockstep::Side::Buy;
    order.price = 150;
    order.quantity = 100;

    auto r1 = engine.newOrder(order);
    order.orderId = 2;
    auto r2 = engine.newOrder(order);

    assert(r2.commandSeq > r1.commandSeq);

    std::cout << "  [PASS] Matching engine sequencing\n";
}

void testDifferential() {
    auto config = makeTestConfig();
    lockstep::MatchingEngine engine(config);

    for (int i = 0; i < 10; ++i) {
        lockstep::Order order;
        order.clientId = 1;
        order.orderId = static_cast<lockstep::OrderId>(i + 1);
        order.instrumentId = 1;
        order.side = (i % 2 == 0) ? lockstep::Side::Buy : lockstep::Side::Sell;
        order.price = 150 + (i % 5);
        order.quantity = static_cast<lockstep::Quantity>(10 + i);

        engine.newOrder(order);
    }

    std::string error;
    assert(engine.verifyAgainstReference(error));

    std::cout << "  [PASS] Matching engine differential\n";
}

void testInvariants() {
    auto config = makeTestConfig();
    lockstep::MatchingEngine engine(config);

    lockstep::Order order;
    order.clientId = 1;
    order.orderId = 1;
    order.instrumentId = 1;
    order.side = lockstep::Side::Buy;
    order.price = 150;
    order.quantity = 100;

    engine.newOrder(order);

    std::string error;
    assert(engine.checkInvariants(error));

    std::cout << "  [PASS] Matching engine invariants\n";
}

void testKillSwitch() {
    auto config = makeTestConfig();
    lockstep::MatchingEngine engine(config);

    lockstep::Order order;
    order.clientId = 1;
    order.orderId = 1;
    order.instrumentId = 1;
    order.side = lockstep::Side::Buy;
    order.price = 150;
    order.quantity = 100;

    assert(engine.newOrder(order).success);
    engine.setKillSwitch(true);
    order.orderId = 2;
    auto result = engine.newOrder(order);
    assert(!result.success);
    assert(result.reason == lockstep::RejectionReason::KillSwitchActive);
    auto replace = engine.replaceOrder(1, 1, 2, 1, 151, 200);
    assert(!replace.success);
    assert(replace.reason == lockstep::RejectionReason::KillSwitchActive);
    const auto original = engine.getBook(1)->findOrder(1, 1);
    assert(original && original->get().price == 150 && original->get().quantity == 100);
    assert(!engine.getBook(1)->findOrder(1, 2));
    assert(engine.cancelOrder(1, 1, 1).success);
    assert(engine.totalOrderCount() == 0);
    engine.setKillSwitch(false);
    assert(engine.newOrder(order).success);
    assert(engine.replaceOrder(1, 2, 3, 1, 151, 200).success);
    std::string error;
    assert(engine.verifyAgainstReference(error));

    std::cout << "  [PASS] Matching engine kill switch\n";
}

void testAmbiguousInstrumentlessCancel() {
    for (bool reverse : {false, true}) {
        auto config = makeTestConfig();
        auto second = config.instruments.front();
        second.id = 2;
        config.instruments.push_back(second);
        if (reverse)
            std::swap(config.instruments[0], config.instruments[1]);
        lockstep::MatchingEngine engine(config);
        lockstep::Order order;
        order.clientId = 1;
        order.orderId = 42;
        order.instrumentId = reverse ? 2 : 1;
        order.side = lockstep::Side::Buy;
        order.price = 150;
        order.quantity = 20;
        assert(engine.newOrder(order).success);
        order.instrumentId = reverse ? 1 : 2;
        assert(engine.newOrder(order).success);
        // The legacy cancel has no instrument field. Never choose a book
        // according to hash traversal order when both are live.
        const auto ambiguous = engine.cancelOrder(1, 42);
        assert(!ambiguous.success);
        assert(ambiguous.reason == lockstep::RejectionReason::InvalidMessage);
        assert(engine.totalOrderCount() == 2);
        assert(engine.getBook(1)->findOrder(1, 42));
        assert(engine.getBook(2)->findOrder(1, 42));
        std::string error;
        assert(engine.verifyAgainstReference(error));
        assert(engine.cancelOrder(1, 42, 2).success);
        assert(engine.cancelOrder(1, 42).success);
        assert(engine.totalOrderCount() == 0);
        assert(!engine.cancelOrder(1, 42).success);
        assert(engine.verifyAgainstReference(error));
    }
    std::cout << "  [PASS] Ambiguous instrumentless cancellation is atomic\n";
}

void testReservedInstrumentId() {
    auto config = makeTestConfig();
    config.instruments.front().id = lockstep::INVALID_INSTRUMENT_ID;
    bool rejected = false;
    try {
        lockstep::MatchingEngine engine(config);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    assert(rejected);

    // The immediately preceding real identifier is still valid, including
    // the legacy instrumentless cancellation path.
    config.instruments.front().id = lockstep::INVALID_INSTRUMENT_ID - 1;
    lockstep::MatchingEngine engine(config);
    lockstep::Order order;
    order.clientId = 1;
    order.orderId = 42;
    order.instrumentId = config.instruments.front().id;
    order.side = lockstep::Side::Buy;
    order.price = 150;
    order.quantity = 20;
    assert(engine.newOrder(order).success);
    assert(engine.cancelOrder(1, 42).success);
    assert(engine.totalOrderCount() == 0);
}

void testDepthTotalsBeyondSingleLevelRange() {
    using namespace lockstep;
    MatchingEngine engine(makeTestConfig());
    ReferenceBook reference;
    constexpr Quantity q = std::numeric_limits<Quantity>::max();
    constexpr std::uint64_t expected = 2ULL * q;
    for (Side side : {Side::Buy, Side::Sell}) {
        for (int i = 0; i < 2; ++i) {
            Order order;
            order.clientId = 1;
            order.orderId = static_cast<OrderId>((side == Side::Buy ? 1 : 3) + i);
            order.instrumentId = 1;
            order.side = side;
            order.price = (side == Side::Buy ? 120 : 180) + i;
            order.quantity = q;
            auto copy = order;
            assert(engine.newOrder(order).success);
            assert(reference.newOrder(copy).success);
        }
    }
    ClientBook client(1);
    client.installSnapshot({{120, q}, {121, q}}, {{180, q}, {181, q}}, 4, 0);
    const auto* book = engine.getBook(1);
    std::cout << "Expected depth: " << expected << std::endl;
    std::cout << "Optimized bid: " << book->totalBidQuantity() << std::endl;
    std::cout << "Optimized ask: " << book->totalAskQuantity() << std::endl;
    std::cout << "Reference bid: " << reference.totalBidQuantity() << std::endl;
    std::cout << "Reference ask: " << reference.totalAskQuantity() << std::endl;
    std::cout << "Client bid: " << client.totalBidQuantity() << std::endl;
    std::cout << "Client ask: " << client.totalAskQuantity() << std::endl;
    assert(book->bidQuantity(120) == q && book->askQuantity(180) == q);
    assert(book->totalBidQuantity() == expected && book->totalAskQuantity() == expected);
    assert(reference.totalBidQuantity() == expected && reference.totalAskQuantity() == expected);
    assert(client.totalBidQuantity() == expected && client.totalAskQuantity() == expected);
    assert(engine.cancelOrder(1, 1, 1).success);
    assert(reference.cancelOrder(1, 1).success);
    client.installSnapshot({{121, q}}, {{180, q}, {181, q}}, 5, 0);
    assert(book->totalBidQuantity() == q && reference.totalBidQuantity() == q &&
           client.totalBidQuantity() == q);
    assert(book->totalAskQuantity() == expected && reference.totalAskQuantity() == expected &&
           client.totalAskQuantity() == expected);
}

void testRejectedReplacePreservesReferenceState() {
    using namespace lockstep;
    unsigned consistent = 0;
    for (unsigned defect = 0; defect < 4; ++defect) {
        auto config = makeTestConfig();
        config.instruments.front().tickSize = 2;
        MatchingEngine engine(config);
        Order order;
        order.clientId = 1;
        order.orderId = 1;
        order.instrumentId = 1;
        order.price = 150;
        order.quantity = 100;
        assert(engine.newOrder(order).success);
        Price price = 150;
        OrderId id = 2;
        Quantity quantity = 100;
        if (defect == 0)
            price = 202;
        if (defect == 1)
            price = 151;
        if (defect == 2)
            id = INVALID_ORDER_ID;
        if (defect == 3) {
            order.orderId = 3;
            order.price = 152;
            order.quantity = std::numeric_limits<Quantity>::max();
            assert(engine.newOrder(order).success);
            price = 152;
            quantity = 1;
        }
        std::string error;
        assert(engine.verifyAgainstReference(error));
        const auto result = engine.replaceOrder(1, 1, id, 1, price, quantity);
        assert(!result.success);
        const auto original = engine.getBook(1)->findOrder(1, 1);
        assert(original && original->get().price == 150 && original->get().quantity == 100);
        if (engine.verifyAgainstReference(error))
            ++consistent;
    }
    std::cout << "Rejected replace reference parity: " << consistent << "/4" << std::endl;
    assert(consistent == 4);

    MatchingEngine engine(makeTestConfig());
    Order order;
    order.clientId = 1;
    order.orderId = 1;
    order.instrumentId = 1;
    order.price = 150;
    order.quantity = 100;
    assert(engine.newOrder(order).success);
    assert(engine.replaceOrder(1, 1, 2, 1, 151, 80).success);
    std::string error;
    assert(engine.verifyAgainstReference(error));
    assert(engine.cancelOrder(1, 2, 1).success);
    assert(engine.verifyAgainstReference(error));
}

}  // namespace

int runMatchingEngineTests() {
    std::cout << "Running matching engine tests...\n";
    testNewOrder();
    testSequencing();
    testDifferential();
    testInvariants();
    testKillSwitch();
    testAmbiguousInstrumentlessCancel();
    testReservedInstrumentId();
    testDepthTotalsBeyondSingleLevelRange();
    testRejectedReplacePreservesReferenceState();
    return 0;
}
