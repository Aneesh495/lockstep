#include <cassert>
#include <iostream>
#include <limits>
#include "lockstep/engine/order_book.hpp"
#include "lockstep/engine/reference_book.hpp"

namespace {

lockstep::OrderBook::Config makeTestConfig() {
    lockstep::OrderBook::Config config;
    config.instrumentId = 1;
    config.minPrice = 100;
    config.maxPrice = 200;
    config.tickSize = 1;
    config.maxOrders = 1000;
    return config;
}

void testNewOrder() {
    auto config = makeTestConfig();
    lockstep::OrderBook book(config);

    lockstep::Order order;
    order.clientId = 1;
    order.orderId = 1;
    order.instrumentId = 1;
    order.side = lockstep::Side::Buy;
    order.price = 150;
    order.quantity = 100;

    auto result = book.newOrder(order);
    assert(result.success);
    assert(book.orderCount() == 1);
    assert(book.bestBid() == 150);

    std::cout << "  [PASS] Order book new order\n";
}

void testMatching() {
    auto config = makeTestConfig();
    lockstep::OrderBook book(config);

    lockstep::Order buy;
    buy.clientId = 1;
    buy.orderId = 1;
    buy.side = lockstep::Side::Buy;
    buy.price = 150;
    buy.quantity = 100;
    book.newOrder(buy);

    lockstep::Order sell;
    sell.clientId = 2;
    sell.orderId = 2;
    sell.side = lockstep::Side::Sell;
    sell.price = 140;
    sell.quantity = 50;

    auto result = book.newOrder(sell);
    assert(result.success);
    assert(result.filledQuantity == 50);
    assert(!result.matches.empty());
    assert(book.orderCount() == 1);

    std::cout << "  [PASS] Order book matching\n";
}

void testCancel() {
    auto config = makeTestConfig();
    lockstep::OrderBook book(config);

    lockstep::Order order;
    order.clientId = 1;
    order.orderId = 1;
    order.side = lockstep::Side::Buy;
    order.price = 150;
    order.quantity = 100;
    book.newOrder(order);

    auto result = book.cancelOrder(1, 1);
    assert(result.success);
    assert(book.orderCount() == 0);

    std::cout << "  [PASS] Order book cancel\n";
}

void testReplace() {
    auto config = makeTestConfig();
    lockstep::OrderBook book(config);

    lockstep::Order order;
    order.clientId = 1;
    order.orderId = 1;
    order.side = lockstep::Side::Buy;
    order.price = 150;
    order.quantity = 100;
    book.newOrder(order);

    auto result = book.replaceOrder(1, 1, 2, 160, 50);
    assert(result.success);

    auto found = book.findOrder(1, 2);
    assert(found.has_value());
    (void)found;

    std::cout << "  [PASS] Order book replace\n";
}

void testRejectedReplacePreservesOriginalPriority() {
    bool valid = true;
    for (const auto side : {lockstep::Side::Buy, lockstep::Side::Sell}) {
        auto config = makeTestConfig();
        config.maxOrders = 3;
        lockstep::OrderBook book(config);
        lockstep::ReferenceBook reference;
        const auto opposite =
            side == lockstep::Side::Buy ? lockstep::Side::Sell : lockstep::Side::Buy;
        const lockstep::Price crossing = side == lockstep::Side::Buy ? 160 : 140;
        auto add = [&](lockstep::ClientId client, lockstep::OrderId id, lockstep::Side dir,
                       lockstep::Price price) {
            lockstep::Order order;
            order.clientId = client;
            order.orderId = id;
            order.instrumentId = 1;
            order.side = dir;
            order.price = price;
            order.quantity = 10;
            auto referenceOrder = order;
            assert(book.newOrder(order).success);
            assert(reference.newOrder(referenceOrder).success);
        };
        add(1, 1, side, 150);
        add(2, 2, side, 150);
        add(1, 3, opposite, crossing);
        const auto before = book.computeDigest();
        const auto rejected = book.replaceOrder(1, 1, 4, crossing, 10);
        const auto refRejected = reference.replaceOrder(1, 1, 4, crossing, 10);
        assert(!refRejected.success && refRejected.reason == rejected.reason);
        assert(reference.computeDigest() == before);
        const auto original = book.findOrder(1, 1);
        if (rejected.success || rejected.reason != lockstep::RejectionReason::SelfTradePrevention ||
            !rejected.matches.empty() || !original || book.findOrder(1, 4) ||
            book.computeDigest() != before || book.orderCount() != 3) {
            std::cerr << "Rejected self-trade replace changed the original book\n";
            valid = false;
        }
        lockstep::Order taker;
        taker.clientId = 3;
        taker.orderId = 5;
        taker.instrumentId = 1;
        taker.side = opposite;
        taker.price = 150;
        taker.quantity = 10;
        taker.tif = lockstep::TimeInForce::IOC;
        auto refTaker = taker;
        const auto fill = book.newOrder(taker);
        const auto refFill = reference.newOrder(refTaker);
        assert(refFill.success && refFill.matches.size() == 1);
        assert(refFill.matches[0].passiveOrderId == 1);
        if (!fill.success || fill.filledQuantity != 10 || fill.matches.size() != 1 ||
            fill.matches[0].passiveOrderId != 1) {
            std::cerr << "Rejected replace lost original FIFO priority\n";
            valid = false;
        }
        std::string error;
        assert(book.checkInvariants(error));
    }
    assert(valid);
    std::cout << "  [PASS] Rejected replace preserves original and FIFO\n";
}

void testCrossedBook() {
    auto config = makeTestConfig();
    lockstep::OrderBook book(config);

    lockstep::Order buy;
    buy.clientId = 1;
    buy.orderId = 1;
    buy.side = lockstep::Side::Buy;
    buy.price = 150;
    buy.quantity = 100;
    book.newOrder(buy);

    lockstep::Order sell;
    sell.clientId = 2;
    sell.orderId = 2;
    sell.side = lockstep::Side::Sell;
    sell.price = 140;
    sell.quantity = 100;

    auto result = book.newOrder(sell);
    assert(result.success);
    assert(result.filledQuantity == 100);

    std::string error;
    assert(book.checkInvariants(error));

    std::cout << "  [PASS] Order book not crossed\n";
}

void testFullPoolMatching() {
    // The pool contains exactly one resting order. Incoming marketable
    // orders do not require an allocation unless a remainder must rest.
    for (const auto side : {lockstep::Side::Buy, lockstep::Side::Sell}) {
        using Tif = lockstep::TimeInForce;
        for (const auto tif : {Tif::IOC, Tif::FOK, Tif::GTC}) {
            auto config = makeTestConfig();
            config.maxOrders = 1;
            lockstep::OrderBook book(config);

            lockstep::Order passive;
            passive.instrumentId = 1;
            passive.clientId = 1;
            passive.orderId = 1;
            passive.side = side == lockstep::Side::Buy ? lockstep::Side::Sell : lockstep::Side::Buy;
            passive.price = 150;
            passive.quantity = 10;
            assert(book.newOrder(passive).success);
            assert(book.orderCount() == 1);

            lockstep::Order incoming = passive;
            incoming.clientId = 2;
            incoming.orderId = 2;
            incoming.side = side;
            incoming.tif = tif;
            incoming.quantity = 4;
            auto fill = book.newOrder(incoming);
            assert(fill.success);
            assert(fill.filledQuantity == 4);
            assert(fill.matches.size() == 1);
            assert(book.orderCount() == 1);
            auto resting = book.findOrder(1, 1);
            assert(resting.has_value());
            assert(resting->get().remainingQuantity() == 6);

            incoming.executedQuantity = 0;
            incoming.orderId = 3;
            incoming.quantity = 7;
            auto remainder = book.newOrder(incoming);
            if (tif == lockstep::TimeInForce::FOK) {
                assert(!remainder.success);
                assert(remainder.reason == lockstep::RejectionReason::FOKCannotFill);
                assert(remainder.matches.empty());
                assert(book.orderCount() == 1);
                assert(book.findOrder(1, 1)->get().remainingQuantity() == 6);
            } else {
                assert(remainder.success);
                assert(remainder.filledQuantity == 6);
                assert(!book.findOrder(1, 1).has_value());
                assert(book.orderCount() == (tif == lockstep::TimeInForce::GTC ? 1U : 0U));
                if (tif == lockstep::TimeInForce::GTC) {
                    assert(book.findOrder(2, 3)->get().remainingQuantity() == 1);
                    incoming.executedQuantity = 0;
                    incoming.orderId = 4;
                    assert(!book.newOrder(incoming).success);
                }
            }
            std::string error;
            assert(book.checkInvariants(error));
        }
    }
    std::cout << "  [PASS] Matching at full resting-order capacity\n";
}

void testSnapshotInstallValidation() {
    using namespace lockstep;
    for (const auto side : {Side::Buy, Side::Sell}) {
        auto config = makeTestConfig();
        config.maxOrders = 8;
        OrderBook book(config);
        Order good;
        good.instrumentId = config.instrumentId;
        good.clientId = 1;
        good.orderId = 1;
        good.side = side;
        good.price = 150;
        good.quantity = std::numeric_limits<Quantity>::max();
        good.status = OrderStatus::Live;
        assert(book.installOrder(good));

        const auto digest = book.computeDigest();
        const auto next = book.nextMatchId();
        auto reject = [&](Order bad) {
            assert(!book.installOrder(bad));
            assert(book.computeDigest() == digest);
            assert(book.orderCount() == 1);
            assert(book.nextMatchId() == next);
            std::string error;
            assert(book.checkInvariants(error));
        };
        Order bad = good;
        bad.clientId = 2;
        bad.orderId = 2;
        bad.quantity = 1;
        // same-side level total would overflow
        reject(bad);
        bad.price = side == Side::Buy ? 149 : 151;
        bad.executedQuantity = 2;
        // unsigned remaining quantity would underflow
        reject(bad);
        bad.executedQuantity = 0;
        bad.side = static_cast<Side>(2);
        reject(bad);
        bad.side = side;
        bad.tif = TimeInForce::IOC;
        reject(bad);
        bad.tif = TimeInForce::GTC;
        bad.status = OrderStatus::Canceled;
        reject(bad);
        bad.status = OrderStatus::Live;
        bad.clientId = INVALID_CLIENT_ID;
        reject(bad);
        bad.clientId = 2;
        bad.orderId = INVALID_ORDER_ID;
        reject(bad);
        bad.orderId = 2;
        bad.instrumentId = 2;
        reject(bad);
        bad.instrumentId = 1;
        bad.side = side == Side::Buy ? Side::Sell : Side::Buy;
        bad.price = 150;
        // cannot restore a crossed book
        reject(bad);

        // A valid partially filled resting order at a different level preserves
        // remaining size; an unfillable FOK cannot partially mutate that book.
        Order partial = good;
        partial.clientId = 3;
        partial.orderId = 3;
        partial.price = side == Side::Buy ? 149 : 151;
        partial.quantity = 10;
        partial.executedQuantity = 4;
        partial.status = OrderStatus::PartiallyFilled;
        assert(book.installOrder(partial));
        assert(book.findOrder(3, 3)->get().remainingQuantity() == 6);
        std::string error;
        assert(book.checkInvariants(error));
    }
    std::cout << "  [PASS] Snapshot resting order validation and atomic rejection\n";
}

}  // namespace

int runOrderBookTests() {
    testNewOrder();
    testMatching();
    testCancel();
    testReplace();
    testRejectedReplacePreservesOriginalPriority();
    testCrossedBook();
    testFullPoolMatching();
    testSnapshotInstallValidation();
    return 0;
}
