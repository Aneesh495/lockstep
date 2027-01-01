#include <algorithm>
#include <array>
#include <cassert>
#include <iostream>
#include <limits>
#include <vector>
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

void testNonRestingOrdersIgnoreSaturatedOwnLevel() {
    using namespace lockstep;
    int failures = 0;
    for (const auto side : {Side::Buy, Side::Sell}) {
        auto config = makeTestConfig();
        config.maxOrders = 4;
        OrderBook book(config);
        Order resting;
        resting.instrumentId = 1;
        resting.clientId = 1;
        resting.orderId = 1;
        resting.side = side;
        resting.price = 150;
        resting.quantity = std::numeric_limits<Quantity>::max();
        assert(book.newOrder(resting).success);
        const auto digest = book.computeDigest();
        const auto matchId = book.nextMatchId();
        for (const auto tif : {TimeInForce::IOC, TimeInForce::FOK, TimeInForce::GTC}) {
            Order incoming = resting;
            incoming.clientId = 2;
            incoming.orderId = 2;
            incoming.tif = tif;
            incoming.quantity = 1;
            auto result = book.newOrder(incoming);
            auto want = RejectionReason::InvalidQuantity;
            if (tif == TimeInForce::IOC)
                want = RejectionReason::None;
            if (tif == TimeInForce::FOK)
                want = RejectionReason::FOKCannotFill;
            if (result.success != (tif == TimeInForce::IOC) || result.reason != want ||
                result.filledQuantity != 0 || !result.matches.empty() ||
                book.computeDigest() != digest || book.nextMatchId() != matchId) {
                ++failures;
            }
        }
    }
    std::cout << "  [IOC/FOK] saturated own-side mismatches: " << failures << std::endl;
    assert(failures == 0);
}

void testFokAtomicPriceTimeOracle() {
    using namespace lockstep;
    unsigned cases = 0;
    for (const auto side : {Side::Buy, Side::Sell}) {
        std::array<Price, 4> prices{140, 140, 170, 180};
        if (side == Side::Sell)
            prices = {180, 180, 150, 140};
        const std::array<Quantity, 4> quantities{2, 3, 4, 5};
        for (unsigned own = 0; own <= 4; ++own) {
            for (Price limit : {130, 140, 150, 170, 180, 190}) {
                for (Quantity demand = 1; demand <= 15; ++demand) {
                    auto config = makeTestConfig();
                    config.maxOrders = 4;
                    OrderBook book(config);
                    for (unsigned i = 0; i < 4; ++i) {
                        Order passive;
                        passive.instrumentId = 1;
                        passive.clientId = i == own ? 9 : i + 1;
                        passive.orderId = i + 1;
                        passive.side = side == Side::Buy ? Side::Sell : Side::Buy;
                        passive.price = prices[i];
                        passive.quantity = quantities[i];
                        assert(book.newOrder(passive).success);
                    }
                    // Literal price-time list, constructed independently of
                    // OrderBook's occupancy bitsets and pool links.
                    std::array<Quantity, 4> fills{};
                    Quantity remainder = demand;
                    for (unsigned i = 0; i < 4; ++i) {
                        const bool buy = side == Side::Buy;
                        const bool crosses = buy ? limit >= prices[i] : limit <= prices[i];
                        if (!crosses || i == own || remainder == 0)
                            break;
                        fills[i] = std::min(remainder, quantities[i]);
                        remainder -= fills[i];
                    }
                    Order taker;
                    taker.instrumentId = 1;
                    taker.clientId = 9;
                    taker.orderId = 99;
                    taker.side = side;
                    taker.price = limit;
                    taker.quantity = demand;
                    taker.tif = TimeInForce::FOK;
                    const auto digest = book.computeDigest();
                    const auto nextMatch = book.nextMatchId();
                    assert(book.canFillFok(taker) == (remainder == 0));
                    auto res = book.newOrder(taker);
                    assert(res.success == (remainder == 0));
                    if (remainder != 0) {
                        assert(res.reason == RejectionReason::FOKCannotFill);
                        assert(res.matches.empty());
                        assert(res.filledQuantity == 0 && taker.executedQuantity == 0);
                        assert(book.computeDigest() == digest && book.nextMatchId() == nextMatch);
                        for (unsigned i = 0; i < 4; ++i) {
                            const auto passive = book.findOrder(i == own ? 9 : i + 1, i + 1);
                            assert(passive && passive->get().remainingQuantity() == quantities[i]);
                        }
                        // A subsequent independent IOC still finds the literal
                        // first order, showing failed FOK did not change FIFO.
                        taker.clientId = 99;
                        taker.orderId = 100;
                        taker.quantity = 1;
                        taker.price = side == Side::Buy ? 200 : 100;
                        taker.tif = TimeInForce::IOC;
                        const auto next = book.newOrder(taker);
                        assert(next.success && next.matches.size() == 1);
                        assert(next.matches[0].passiveOrderId == 1);
                        assert(next.matches[0].matchId == nextMatch);
                    } else {
                        assert(res.filledQuantity == demand && taker.executedQuantity == demand);
                        unsigned output = 0;
                        for (unsigned i = 0; i < 4; ++i) {
                            const auto passive = book.findOrder(i == own ? 9 : i + 1, i + 1);
                            if (fills[i] > 0) {
                                assert(output < res.matches.size());
                                const auto& match = res.matches[output];
                                assert(match.passiveOrderId == i + 1 && match.price == prices[i]);
                                assert(match.quantity == fills[i]);
                                assert(match.matchId == nextMatch + output);
                                ++output;
                            }
                            if (fills[i] == quantities[i]) {
                                assert(!passive);
                            } else {
                                assert(passive);
                                const auto expected = quantities[i] - fills[i];
                                assert(passive->get().remainingQuantity() == expected);
                            }
                        }
                        assert(output == res.matches.size());
                        assert(book.nextMatchId() == nextMatch + output);
                    }
                    std::string error;
                    assert(book.checkInvariants(error));
                    ++cases;
                }
            }
        }
    }
    std::cout << "  [FOK] price-time oracle cases: " << cases << std::endl;
    assert(cases == 900);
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
    testFokAtomicPriceTimeOracle();
    testNonRestingOrdersIgnoreSaturatedOwnLevel();
    testSnapshotInstallValidation();
    return 0;
}
