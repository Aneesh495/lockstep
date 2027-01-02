#include "lockstep/engine/order_book.hpp"
#include <algorithm>
#include <cassert>
#include <stdexcept>

namespace lockstep {

namespace {
OrderBook::Config validateConfig(const OrderBook::Config& c) {
    auto span = checkedSub(c.maxPrice, c.minPrice);
    if (!span || *span < 0 || c.minPrice < 0 || c.tickSize <= 0 || *span / c.tickSize > 1000000 ||
        c.maxOrders == 0 || c.maxOrders > 1000000)
        throw std::invalid_argument("Invalid book configuration");
    return c;
}
// Round up to next power of 2
std::uint32_t nextPowerOf2(std::uint32_t n) {
    if (n == 0)
        return 1;
    n--;
    n |= n >> 1;
    n |= n >> 2;
    n |= n >> 4;
    n |= n >> 8;
    n |= n >> 16;
    return n + 1;
}
}  // namespace

OrderBook::OrderBook(const Config& config)
    : config_(validateConfig(config)),
      numPriceLevels_(
          static_cast<std::uint32_t>((config_.maxPrice - config_.minPrice) / config_.tickSize + 1)),
      orderPool_(config.maxOrders),
      orderIndex_(nextPowerOf2(config.maxOrders * 2))  // Lower load factor, power of 2
      ,
      bidLevels_(numPriceLevels_),
      askLevels_(numPriceLevels_) {
    matchBuffer_.reserve(config.maxOrders);
    fokPlan_.reserve(config.maxOrders);
    // Initialize price levels
    for (PriceOffset i = 0; i < numPriceLevels_; ++i) {
        bidLevels_[i].price = offsetToPrice(i);
        bidLevels_[i].priceOffset = i;
        askLevels_[i].price = offsetToPrice(i);
        askLevels_[i].priceOffset = i;
    }

    // Initialize occupancy bitsets
    std::uint32_t numWords = (numPriceLevels_ + 63) / 64;
    bidOccupancy_.resize(numWords, 0);
    askOccupancy_.resize(numWords, 0);
}

OrderBook::Result OrderBook::newOrder(Order& order) {
    Result result;

    // Validate
    if (order.clientId == INVALID_CLIENT_ID || order.orderId == INVALID_ORDER_ID) {
        result.reason = RejectionReason::InvalidMessage;
        return result;
    }
    if (order.side != Side::Buy && order.side != Side::Sell) {
        result.reason = RejectionReason::InvalidSide;
        return result;
    }
    if (order.tif != TimeInForce::GTC && order.tif != TimeInForce::IOC &&
        order.tif != TimeInForce::FOK) {
        result.reason = RejectionReason::InvalidTimeInForce;
        return result;
    }
    if (order.executedQuantity != 0) {
        result.reason = RejectionReason::InvalidQuantity;
        return result;
    }
    if (!isValidPrice(order.price)) {
        result.reason = RejectionReason::InvalidPrice;
        return result;
    }

    if (order.quantity == 0) {
        result.reason = RejectionReason::InvalidQuantity;
        return result;
    }

    if (order.tif == TimeInForce::GTC) {
        auto offset = priceToOffset(order.price);
        const auto& level = order.side == Side::Buy ? bidLevels_[offset] : askLevels_[offset];
        if (wouldOverflowAdd(level.totalQuantity, order.quantity)) {
            result.reason = RejectionReason::InvalidQuantity;
            return result;
        }
    }
    // Check for duplicate
    OrderKey key{order.clientId, order.orderId};
    if (orderIndex_.contains(key)) {
        result.reason = RejectionReason::DuplicateOrderId;
        return result;
    }

    // Incoming orders only need a slot if a GTC remainder must rest.
    // Matching may fully execute the order or free a passive order slot.

    // FOK never enters the incremental matching/resting path. Validate
    // one complete price-time plan, then execute exactly that plan.
    if (order.tif == TimeInForce::FOK) {
        return executeFokPlan(order);
    }

    // Check if marketable (crosses the spread)
    if (order.side == Side::Buy && bestAskOffset_ != INVALID_PRICE_OFFSET) {
        Price bestAskPrice = offsetToPrice(bestAskOffset_);
        if (order.price >= bestAskPrice) {
            // Marketable buy
            result = matchOrder(order);
            if (order.remainingQuantity() == 0 || order.tif == TimeInForce::IOC) {
                // Fully filled or IOC
                result.success = true;
                return result;
            }
            // If still marketable against remaining asks (stopped by self-trade prevention),
            // it must not rest because resting would cross the book
            if (bestAskOffset_ != INVALID_PRICE_OFFSET &&
                order.price >= offsetToPrice(bestAskOffset_)) {
                if (result.filledQuantity == 0) {
                    result.success = false;
                    result.reason = RejectionReason::SelfTradePrevention;
                } else {
                    result.success = true;
                }
                return result;
            }
        }
    } else if (order.side == Side::Sell && bestBidOffset_ != INVALID_PRICE_OFFSET) {
        Price bestBidPrice = offsetToPrice(bestBidOffset_);
        if (order.price <= bestBidPrice) {
            // Marketable sell
            result = matchOrder(order);
            if (order.remainingQuantity() == 0 || order.tif == TimeInForce::IOC) {
                result.success = true;
                return result;
            }
            // If still marketable against remaining bids (stopped by self-trade prevention),
            // it must not rest because resting would cross the book
            if (bestBidOffset_ != INVALID_PRICE_OFFSET &&
                order.price <= offsetToPrice(bestBidOffset_)) {
                if (result.filledQuantity == 0) {
                    result.success = false;
                    result.reason = RejectionReason::SelfTradePrevention;
                } else {
                    result.success = true;
                }
                return result;
            }
        }
    }

    // IOC orders must not rest in the book.
    if (order.tif == TimeInForce::IOC) {
        result.success = true;
        return result;
    }

    // Rest the order
    SlotIndex slot = orderPool_.allocate();
    if (slot == INVALID_SLOT) {
        result.reason = RejectionReason::CapacityExceeded;
        return result;
    }

    Order& newOrder = orderPool_[slot];
    newOrder = order;
    newOrder.status = OrderStatus::Live;
    newOrder.executedQuantity = result.filledQuantity;

    PriceOffset offset = priceToOffset(order.price);
    newOrder.priceLevelOffset = offset;

    // Add to price level
    PriceLevel& level = (order.side == Side::Buy) ? bidLevels_[offset] : askLevels_[offset];
    enqueueOrder(slot, level);

    // Update occupancy bitset
    std::uint32_t wordIdx = offset / 64;
    std::uint32_t bitIdx = offset % 64;
    if (order.side == Side::Buy) {
        bidOccupancy_[wordIdx] |= (1ULL << bitIdx);
        if (bestBidOffset_ == INVALID_PRICE_OFFSET || offset > bestBidOffset_) {
            bestBidOffset_ = offset;
        }
    } else {
        askOccupancy_[wordIdx] |= (1ULL << bitIdx);
        if (bestAskOffset_ == INVALID_PRICE_OFFSET || offset < bestAskOffset_) {
            bestAskOffset_ = offset;
        }
    }

    // Add to index
    orderIndex_.insert(key, slot);

    result.success = true;
    return result;
}

OrderBook::Result OrderBook::cancelOrder(ClientId clientId, OrderId orderId) {
    Result result;

    OrderKey key{clientId, orderId};
    auto slotOpt = orderIndex_.find(key);
    if (!slotOpt) {
        result.reason = RejectionReason::OrderNotFound;
        return result;
    }

    SlotIndex slot = *slotOpt;
    Order& order = orderPool_[slot];

    if (order.isTerminal()) {
        result.reason = RejectionReason::OrderNotLive;
        return result;
    }

    // Remove from price level
    PriceOffset offset = order.priceLevelOffset;
    PriceLevel& level = (order.side == Side::Buy) ? bidLevels_[offset] : askLevels_[offset];
    removeFromQueue(slot, level);

    // Update occupancy bitset if level is empty
    if (level.empty()) {
        std::uint32_t wordIdx = offset / 64;
        std::uint32_t bitIdx = offset % 64;
        if (order.side == Side::Buy) {
            bidOccupancy_[wordIdx] &= ~(1ULL << bitIdx);
            if (bestBidOffset_ == offset) {
                bestBidOffset_ = findBestBid();
            }
        } else {
            askOccupancy_[wordIdx] &= ~(1ULL << bitIdx);
            if (bestAskOffset_ == offset) {
                bestAskOffset_ = findBestAsk();
            }
        }
    }

    // Mark as canceled
    order.status = OrderStatus::Canceled;

    // Remove from index
    orderIndex_.erase(key);

    // Return slot to pool
    orderPool_.deallocate(slot);

    result.success = true;
    return result;
}

OrderBook::Result OrderBook::replaceOrder(ClientId clientId, OrderId oldOrderId, OrderId newOrderId,
                                          Price newPrice, Quantity newQuantity) {
    Result result;

    // Find existing order
    OrderKey oldKey{clientId, oldOrderId};
    auto slotOpt = orderIndex_.find(oldKey);
    if (!slotOpt) {
        result.reason = RejectionReason::OrderNotFound;
        return result;
    }

    SlotIndex slot = *slotOpt;
    Order& oldOrder = orderPool_[slot];

    if (oldOrder.isTerminal()) {
        result.reason = RejectionReason::OrderNotLive;
        return result;
    }

    // Validate new price
    if (!isValidPrice(newPrice)) {
        result.reason = RejectionReason::InvalidPrice;
        return result;
    }

    if (newQuantity == 0) {
        result.reason = RejectionReason::InvalidQuantity;
        return result;
    }

    // Check for duplicate new order ID
    OrderKey newKey{clientId, newOrderId};
    if (newOrderId != oldOrderId && orderIndex_.contains(newKey)) {
        result.reason = RejectionReason::DuplicateOrderId;
        return result;
    }

    if (newOrderId == INVALID_ORDER_ID ||
        wouldOverflowAdd(oldOrder.executedQuantity, newQuantity)) {
        result.reason = RejectionReason::InvalidQuantity;
        return result;
    }
    if (newPrice == oldOrder.price && newQuantity <= oldOrder.remainingQuantity()) {
        auto& level = oldOrder.side == Side::Buy ? bidLevels_[oldOrder.priceLevelOffset]
                                                 : askLevels_[oldOrder.priceLevelOffset];
        level.totalQuantity -= oldOrder.remainingQuantity() - newQuantity;
        oldOrder.quantity = oldOrder.executedQuantity + newQuantity;
        oldOrder.orderId = newOrderId;
        if (newOrderId != oldOrderId) {
            orderIndex_.erase(oldKey);
            orderIndex_.insert(newKey, slot);
        }
        result.success = true;
        return result;
    }
    const auto& targetLevel = oldOrder.side == Side::Buy ? bidLevels_[priceToOffset(newPrice)]
                                                         : askLevels_[priceToOffset(newPrice)];
    Quantity retained = targetLevel.totalQuantity;
    if (newPrice == oldOrder.price)
        retained -= oldOrder.remainingQuantity();
    if (wouldOverflowAdd(retained, newQuantity)) {
        result.reason = RejectionReason::InvalidQuantity;
        return result;
    }
    // A zero-fill self-trade rejection must not retire the original.
    // Canceling an order on the aggressing side cannot change the opposing
    // head, so this check is valid before any book mutation.
    const auto opposingOffset = oldOrder.side == Side::Buy ? bestAskOffset_ : bestBidOffset_;
    if (opposingOffset != INVALID_PRICE_OFFSET) {
        const Price opposingPrice = offsetToPrice(opposingOffset);
        const bool crosses =
            oldOrder.side == Side::Buy ? newPrice >= opposingPrice : newPrice <= opposingPrice;
        const auto& opposingLevel =
            oldOrder.side == Side::Buy ? askLevels_[opposingOffset] : bidLevels_[opposingOffset];
        if (crosses && opposingLevel.head != INVALID_SLOT &&
            wouldSelfTrade(oldOrder, orderPool_[opposingLevel.head])) {
            result.reason = RejectionReason::SelfTradePrevention;
            return result;
        }
    }
    Order replacement = oldOrder;
    replacement.orderId = newOrderId;
    replacement.price = newPrice;
    replacement.quantity = newQuantity;
    replacement.executedQuantity = 0;
    replacement.tif = TimeInForce::GTC;
    cancelOrder(clientId, oldOrderId);
    return newOrder(replacement);
}

std::uint32_t OrderBook::massCancel(ClientId clientId) {
    std::uint32_t canceled = 0;

    orderPool_.forEach([&](SlotIndex, const Order& order) {
        if (order.clientId == clientId) {
            const OrderId id = order.orderId;
            if (cancelOrder(clientId, id).success)
                ++canceled;
        }
    });

    return canceled;
}

std::optional<std::reference_wrapper<Order>> OrderBook::findOrder(ClientId clientId,
                                                                  OrderId orderId) {
    OrderKey key{clientId, orderId};
    auto slotOpt = orderIndex_.find(key);
    if (!slotOpt) {
        return std::nullopt;
    }
    return std::ref(orderPool_[*slotOpt]);
}

std::optional<std::reference_wrapper<const Order>> OrderBook::findOrder(ClientId clientId,
                                                                        OrderId orderId) const {
    OrderKey key{clientId, orderId};
    auto slotOpt = orderIndex_.find(key);
    if (!slotOpt) {
        return std::nullopt;
    }
    return std::cref(orderPool_[*slotOpt]);
}

Price OrderBook::bestBid() const {
    if (bestBidOffset_ == INVALID_PRICE_OFFSET) {
        return 0;
    }
    return offsetToPrice(bestBidOffset_);
}

Price OrderBook::bestAsk() const {
    if (bestAskOffset_ == INVALID_PRICE_OFFSET) {
        return 0;
    }
    return offsetToPrice(bestAskOffset_);
}

Quantity OrderBook::bidQuantity(Price price) const {
    if (!isValidPrice(price))
        return 0;
    PriceOffset offset = priceToOffset(price);
    return bidLevels_[offset].totalQuantity;
}

Quantity OrderBook::askQuantity(Price price) const {
    if (!isValidPrice(price))
        return 0;
    PriceOffset offset = priceToOffset(price);
    return askLevels_[offset].totalQuantity;
}

std::uint64_t OrderBook::totalBidQuantity() const {
    std::uint64_t total = 0;
    for (const auto& level : bidLevels_) {
        total += level.totalQuantity;
    }
    return total;
}

std::uint64_t OrderBook::totalAskQuantity() const {
    std::uint64_t total = 0;
    for (const auto& level : askLevels_) {
        total += level.totalQuantity;
    }
    return total;
}

PriceOffset OrderBook::findBestBid() const {
    // Scan from highest to lowest
    for (int wordIdx = static_cast<int>(bidOccupancy_.size()) - 1; wordIdx >= 0; --wordIdx) {
        std::uint64_t word = bidOccupancy_[static_cast<std::size_t>(wordIdx)];
        if (word == 0)
            continue;

        // Find highest set bit
        int bitIdx = 63 - __builtin_clzll(word);
        return static_cast<PriceOffset>(static_cast<std::uint32_t>(wordIdx) * 64 +
                                        static_cast<std::uint32_t>(bitIdx));
    }
    return INVALID_PRICE_OFFSET;
}

PriceOffset OrderBook::findBestAsk() const {
    // Scan from lowest to highest
    for (std::size_t wordIdx = 0; wordIdx < askOccupancy_.size(); ++wordIdx) {
        std::uint64_t word = askOccupancy_[wordIdx];
        if (word == 0)
            continue;

        // Find lowest set bit
        int bitIdx = __builtin_ctzll(word);
        return static_cast<PriceOffset>(wordIdx * 64 + static_cast<std::uint32_t>(bitIdx));
    }
    return INVALID_PRICE_OFFSET;
}

void OrderBook::enqueueOrder(SlotIndex orderSlot, PriceLevel& level) {
    Order& order = orderPool_[orderSlot];
    order.prev = level.tail;
    order.next = INVALID_SLOT;

    if (level.tail != INVALID_SLOT) {
        orderPool_[level.tail].next = orderSlot;
    } else {
        level.head = orderSlot;
    }
    level.tail = orderSlot;

    level.orderCount++;
    level.totalQuantity += order.remainingQuantity();
}

SlotIndex OrderBook::dequeueOrder(PriceLevel& level) {
    if (level.head == INVALID_SLOT) {
        return INVALID_SLOT;
    }

    SlotIndex slot = level.head;
    Order& order = orderPool_[slot];

    level.head = order.next;
    if (level.head != INVALID_SLOT) {
        orderPool_[level.head].prev = INVALID_SLOT;
    } else {
        level.tail = INVALID_SLOT;
    }

    level.orderCount--;
    level.totalQuantity -= order.remainingQuantity();

    return slot;
}

void OrderBook::removeFromQueue(SlotIndex orderSlot, PriceLevel& level) {
    Order& order = orderPool_[orderSlot];

    if (order.prev != INVALID_SLOT) {
        orderPool_[order.prev].next = order.next;
    } else {
        level.head = order.next;
    }

    if (order.next != INVALID_SLOT) {
        orderPool_[order.next].prev = order.prev;
    } else {
        level.tail = order.prev;
    }

    level.orderCount--;
    level.totalQuantity -= order.remainingQuantity();
}

OrderBook::Result OrderBook::matchOrder(Order& aggressor) {
    Result result;
    matchBuffer_.clear();

    while (aggressor.remainingQuantity() > 0) {
        // Find best opposing side
        PriceOffset bestOffset = (aggressor.side == Side::Buy) ? bestAskOffset_ : bestBidOffset_;

        if (bestOffset == INVALID_PRICE_OFFSET) {
            break;  // No more liquidity
        }

        Price bestPrice = offsetToPrice(bestOffset);

        // Check if aggressor can trade at this price
        if (aggressor.side == Side::Buy && aggressor.price < bestPrice) {
            break;
        }
        if (aggressor.side == Side::Sell && aggressor.price > bestPrice) {
            break;
        }

        // Match against orders at this level
        PriceLevel& level =
            (aggressor.side == Side::Buy) ? askLevels_[bestOffset] : bidLevels_[bestOffset];

        bool selfTrade = false;
        while (aggressor.remainingQuantity() > 0 && level.head != INVALID_SLOT) {
            SlotIndex passiveSlot = level.head;
            Order& passive = orderPool_[passiveSlot];

            // Self-trade prevention
            if (wouldSelfTrade(aggressor, passive)) {
                selfTrade = true;
                break;
            }

            // Calculate fill quantity
            Quantity fillQty = std::min(aggressor.remainingQuantity(), passive.remainingQuantity());

            applyFill(aggressor, level, passiveSlot, fillQty, result);
        }

        // Exit outer loop on self-trade
        if (selfTrade) {
            break;
        }

        if (level.empty()) {
            clearEmptyOpposingLevel(aggressor.side, bestOffset);
        }
    }

    result.success = true;
    return result;
}

void OrderBook::applyFill(Order& aggressor, PriceLevel& level, SlotIndex slot, Quantity fillQty,
                          Result& result) {
    Order& passive = orderPool_[slot];
    assert(level.head == slot && fillQty > 0);
    assert(fillQty <= passive.remainingQuantity() && fillQty <= aggressor.remainingQuantity());

    Match match;
    match.matchId = nextMatchId_++;
    match.passiveOrderId = passive.orderId;
    match.aggressiveOrderId = aggressor.orderId;
    match.passiveClientId = passive.clientId;
    match.aggressiveClientId = aggressor.clientId;
    match.price = level.price;
    match.quantity = fillQty;
    match.aggressiveLiquidity = Liquidity::Aggressive;
    matchBuffer_.push_back(match);
    result.matches = matchBuffer_;
    result.filledQuantity += fillQty;

    aggressor.executedQuantity += fillQty;
    passive.executedQuantity += fillQty;
    level.totalQuantity -= fillQty;
    if (passive.remainingQuantity() == 0) {
        orderIndex_.erase(OrderKey{passive.clientId, passive.orderId});
        dequeueOrder(level);
        passive.status = OrderStatus::Filled;
        orderPool_.deallocate(slot);
    }
}

void OrderBook::clearEmptyOpposingLevel(Side side, PriceOffset offset) {
    const auto word = offset / 64;
    const auto bit = offset % 64;
    if (side == Side::Buy) {
        askOccupancy_[word] &= ~(1ULL << bit);
        bestAskOffset_ = findBestAsk();
    } else {
        bidOccupancy_[word] &= ~(1ULL << bit);
        bestBidOffset_ = findBestBid();
    }
}

OrderBook::Result OrderBook::executeFokPlan(Order& aggressor) {
    Result result;
    fokPlan_.clear();
    matchBuffer_.clear();
    if (!buildFokPlan(aggressor, &fokPlan_)) {
        fokPlan_.clear();
        result.reason = RejectionReason::FOKCannotFill;
        return result;
    }
    // The engine owns the book on one matching thread. No mutation,
    // allocation, or intervening order occurs between planning and applying
    // these bounded positive fills, in their original price-time order.
    for (const auto& fill : fokPlan_) {
        auto& levels = aggressor.side == Side::Buy ? askLevels_ : bidLevels_;
        auto& level = levels[fill.offset];
        applyFill(aggressor, level, fill.slot, fill.quantity, result);
        if (level.empty()) {
            clearEmptyOpposingLevel(aggressor.side, fill.offset);
        }
    }
    assert(aggressor.remainingQuantity() == 0);
    result.success = true;
    return result;
}

bool OrderBook::wouldSelfTrade(const Order& aggressor, const Order& passive) const {
    return aggressor.clientId == passive.clientId;
}

bool OrderBook::checkInvariants(std::string& error) const {
    // Diagnostic path only: independently reconcile queues, occupancy and
    // index membership. A visited bitmap bounds traversal even on a cycle.
    std::vector<bool> visited(orderPool_.capacity(), false);
    std::uint32_t liveOrders = 0;
    auto fail = [&](const char* message) {
        error = message;
        return false;
    };
    auto checkSide = [&](Side side, const std::vector<PriceLevel>& levels,
                         const std::vector<std::uint64_t>& occupancy, PriceOffset best) {
        PriceOffset expectedBest = INVALID_PRICE_OFFSET;
        for (PriceOffset offset = 0; offset < numPriceLevels_; ++offset) {
            const auto& level = levels[offset];
            const bool occupied = (occupancy[offset / 64] & (1ULL << (offset % 64))) != 0;
            if (occupied != (level.head != INVALID_SLOT))
                return fail("Price level occupancy mismatch");
            if (occupied && (side == Side::Buy || expectedBest == INVALID_PRICE_OFFSET))
                expectedBest = offset;
            SlotIndex slot = level.head;
            SlotIndex previous = INVALID_SLOT;
            std::uint32_t count = 0;
            std::uint64_t quantity = 0;
            while (slot != INVALID_SLOT) {
                if (!orderPool_.isAllocated(slot) || visited[slot])
                    return fail("Invalid or repeated queue slot");
                visited[slot] = true;
                const auto& order = orderPool_[slot];
                if (order.prev != previous || order.side != side ||
                    order.priceLevelOffset != offset || order.price != offsetToPrice(offset))
                    return fail("Order queue linkage or price mismatch");
                if (!order.isActive() || order.tif != TimeInForce::GTC ||
                    order.executedQuantity >= order.quantity)
                    return fail("Invalid resting order state");
                const auto indexed = orderIndex_.find({order.clientId, order.orderId});
                if (!indexed || *indexed != slot)
                    return fail("Order identity and index mismatch");
                ++count;
                quantity += order.remainingQuantity();
                previous = slot;
                slot = order.next;
            }
            if (level.tail != previous || level.orderCount != count ||
                level.totalQuantity != quantity)
                return fail("Price level tail, count or quantity mismatch");
            liveOrders += count;
        }
        if (expectedBest != best)
            return fail("Best price offset mismatch");
        const auto trailing = numPriceLevels_ % 64;
        if (trailing != 0 && (occupancy.back() >> trailing) != 0)
            return fail("Occupancy bits outside legal price levels");
        return true;
    };

    if (!checkSide(Side::Buy, bidLevels_, bidOccupancy_, bestBidOffset_) ||
        !checkSide(Side::Sell, askLevels_, askOccupancy_, bestAskOffset_))
        return false;
    if (bestBidOffset_ != INVALID_PRICE_OFFSET && bestAskOffset_ != INVALID_PRICE_OFFSET &&
        bestBidOffset_ >= bestAskOffset_)
        return fail("Book is crossed");

    bool validIndex = true;
    std::uint32_t indexedOrders = 0;
    orderIndex_.forEach([&](const OrderKey& key, SlotIndex slot) {
        if (!orderPool_.isAllocated(slot) || !visited[slot]) {
            validIndex = false;
            return;
        }
        const auto& order = orderPool_[slot];
        if (!(key == OrderKey{order.clientId, order.orderId}))
            validIndex = false;
        ++indexedOrders;
    });
    if (!validIndex || indexedOrders != liveOrders || liveOrders != orderPool_.size())
        return fail("Order pool, queue and index membership mismatch");
    return true;
}

bool OrderBook::canFillFok(const Order& aggressor) const {
    return buildFokPlan(aggressor, nullptr);
}

bool OrderBook::buildFokPlan(const Order& aggressor, std::vector<PlannedFill>* plan) const {
    if (aggressor.quantity == 0 || aggressor.executedQuantity != 0 ||
        (aggressor.side != Side::Buy && aggressor.side != Side::Sell)) {
        return false;
    }
    Quantity remaining = aggressor.quantity;
    std::uint32_t visited = 0;
    // 0: continue to next price, 1: complete, -1: hard stop.
    auto visit = [&](PriceOffset offset, const PriceLevel& level) {
        SlotIndex curr = level.head;
        SlotIndex prev = INVALID_SLOT;
        while (curr != INVALID_SLOT) {
            if (++visited > config_.maxOrders || !orderPool_.isAllocated(curr))
                return -1;
            const Order& passive = orderPool_[curr];
            if (passive.prev != prev || passive.priceLevelOffset != offset ||
                passive.side == aggressor.side || passive.remainingQuantity() == 0 ||
                wouldSelfTrade(aggressor, passive)) {
                return -1;
            }
            const auto fill = std::min(remaining, passive.remainingQuantity());
            if (plan)
                plan->push_back(PlannedFill{curr, offset, fill});
            remaining -= fill;
            if (remaining == 0)
                return 1;
            prev = curr;
            curr = passive.next;
        }
        return 0;
    };

    if (aggressor.side == Side::Buy) {
        for (std::size_t wordIdx = 0; wordIdx < askOccupancy_.size(); ++wordIdx) {
            std::uint64_t word = askOccupancy_[wordIdx];
            while (word != 0) {
                int bitIdx = __builtin_ctzll(word);
                PriceOffset offset =
                    static_cast<PriceOffset>(wordIdx * 64 + static_cast<std::uint32_t>(bitIdx));
                if (aggressor.price < offsetToPrice(offset))
                    return false;
                int outcome = visit(offset, askLevels_[offset]);
                if (outcome != 0)
                    return outcome > 0;
                word &= ~(1ULL << bitIdx);
            }
        }
    } else {
        for (int wordIdx = static_cast<int>(bidOccupancy_.size()) - 1; wordIdx >= 0; --wordIdx) {
            std::uint64_t word = bidOccupancy_[static_cast<std::size_t>(wordIdx)];
            while (word != 0) {
                int bitIdx = 63 - __builtin_clzll(word);
                PriceOffset offset = static_cast<PriceOffset>(
                    static_cast<std::uint32_t>(wordIdx) * 64 + static_cast<std::uint32_t>(bitIdx));
                if (aggressor.price > offsetToPrice(offset))
                    return false;
                int outcome = visit(offset, bidLevels_[offset]);
                if (outcome != 0)
                    return outcome > 0;
                word &= ~(1ULL << bitIdx);
            }
        }
    }
    return false;
}

void OrderBook::clear() {
    orderPool_.clear();
    orderIndex_.clear();
    for (auto& level : bidLevels_) {
        level.head = INVALID_SLOT;
        level.tail = INVALID_SLOT;
        level.orderCount = 0;
        level.totalQuantity = 0;
    }
    for (auto& level : askLevels_) {
        level.head = INVALID_SLOT;
        level.tail = INVALID_SLOT;
        level.orderCount = 0;
        level.totalQuantity = 0;
    }
    std::fill(bidOccupancy_.begin(), bidOccupancy_.end(), 0);
    std::fill(askOccupancy_.begin(), askOccupancy_.end(), 0);
    bestBidOffset_ = INVALID_PRICE_OFFSET;
    bestAskOffset_ = INVALID_PRICE_OFFSET;
    nextMatchId_ = 1;
}

bool OrderBook::installOrder(const Order& order) {
    // A restored book row must be a legal resting order. Validate before
    // subtracting quantities or touching the pool, queue, or occupancy.
    if (!isValidPrice(order.price) || order.executedQuantity >= order.quantity)
        return false;
    if (order.clientId == INVALID_CLIENT_ID || order.orderId == INVALID_ORDER_ID)
        return false;
    if (config_.instrumentId != INVALID_INSTRUMENT_ID && order.instrumentId != config_.instrumentId)
        return false;
    if (order.side != Side::Buy && order.side != Side::Sell)
        return false;
    if (order.tif != TimeInForce::GTC || !order.isActive())
        return false;
    const auto offset = priceToOffset(order.price);
    const auto& target = order.side == Side::Buy ? bidLevels_[offset] : askLevels_[offset];
    if (wouldOverflowAdd(target.totalQuantity, order.remainingQuantity()) ||
        (order.side == Side::Buy && bestAskOffset_ != INVALID_PRICE_OFFSET &&
         offset >= bestAskOffset_) ||
        (order.side == Side::Sell && bestBidOffset_ != INVALID_PRICE_OFFSET &&
         offset <= bestBidOffset_)) {
        return false;
    }
    OrderKey key{order.clientId, order.orderId};
    if (orderIndex_.contains(key) || orderPool_.full()) {
        return false;
    }

    SlotIndex slot = orderPool_.allocate();
    if (slot == INVALID_SLOT) {
        return false;
    }

    Order& newOrder = orderPool_[slot];
    newOrder = order;
    newOrder.priceLevelOffset = offset;

    PriceLevel& level = (order.side == Side::Buy) ? bidLevels_[offset] : askLevels_[offset];
    enqueueOrder(slot, level);

    std::uint32_t wordIdx = offset / 64;
    std::uint32_t bitIdx = offset % 64;
    if (order.side == Side::Buy) {
        bidOccupancy_[wordIdx] |= (1ULL << bitIdx);
        if (bestBidOffset_ == INVALID_PRICE_OFFSET || offset > bestBidOffset_) {
            bestBidOffset_ = offset;
        }
    } else {
        askOccupancy_[wordIdx] |= (1ULL << bitIdx);
        if (bestAskOffset_ == INVALID_PRICE_OFFSET || offset < bestAskOffset_) {
            bestAskOffset_ = offset;
        }
    }

    orderIndex_.insert(key, slot);
    return true;
}

std::uint64_t OrderBook::computeDigest() const {
    std::uint64_t digest = 1469598103934665603ULL;
    forEachOrderInPriceTimeOrder([&](const Order& o) {
        for (std::uint64_t v :
             {static_cast<std::uint64_t>(o.price), o.orderId,
              static_cast<std::uint64_t>(o.clientId), static_cast<std::uint64_t>(o.side),
              static_cast<std::uint64_t>(o.quantity),
              static_cast<std::uint64_t>(o.executedQuantity)}) {
            digest = (digest ^ v) * 1099511628211ULL;
        }
    });
    return digest;
}

}  // namespace lockstep
