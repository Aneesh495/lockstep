#include <cassert>
#include <iostream>
#include "lockstep/engine/order_book.hpp"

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

}  // namespace

int runOrderBookTests() {
    testNewOrder();
    testMatching();
    testCancel();
    testReplace();
    testCrossedBook();
    testFullPoolMatching();
    return 0;
}
