#pragma once

#include <bitset>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>
#include "lockstep/common/checked_math.hpp"
#include "lockstep/common/types.hpp"
#include "lockstep/containers/fixed_robin_hood_map.hpp"
#include "lockstep/containers/object_pool.hpp"
#include "lockstep/engine/order.hpp"
#include "lockstep/engine/price_level.hpp"

namespace lockstep {

// Optimized price-time order book.
// Fixed-capacity, zero heap allocations after initialization.
// Preallocated price levels indexed by legal price offset.
// Isolated matching-core benches gate >=5M commands/s and p99 <1us
// (see docs/BENCHMARKS.md); network and WAL are excluded from those numbers.

class OrderBook {
   public:
    // Result of an operation
    struct Result {
        bool success = false;
        RejectionReason reason = RejectionReason::None;
        Quantity filledQuantity = 0;
        // View remains valid until the next operation on this book.
        std::span<Match> matches;
    };

    // Configuration
    struct Config {
        InstrumentId instrumentId = INVALID_INSTRUMENT_ID;
        Price minPrice = 0;
        Price maxPrice = 1000000;
        Price tickSize = 1;
        std::uint32_t maxOrders = 100000;
        std::uint32_t maxOrdersPerLevel = 1000;
    };

    explicit OrderBook(const Config& config);

    // Order operations
    Result newOrder(Order& order);
    Result cancelOrder(ClientId clientId, OrderId orderId);
    Result replaceOrder(ClientId clientId, OrderId oldOrderId, OrderId newOrderId, Price newPrice,
                        Quantity newQuantity);
    std::uint32_t massCancel(ClientId clientId);

    // Access
    std::optional<std::reference_wrapper<Order>> findOrder(ClientId clientId, OrderId orderId);
    std::optional<std::reference_wrapper<const Order>> findOrder(ClientId clientId,
                                                                 OrderId orderId) const;

    // Market data
    Price bestBid() const;
    Price bestAsk() const;
    Quantity bidQuantity(Price price) const;
    Quantity askQuantity(Price price) const;

    // State
    std::uint32_t orderCount() const { return orderPool_.size(); }
    bool empty() const { return orderPool_.empty(); }
    const Config& config() const { return config_; }

    void clear();
    bool installOrder(const Order& order);

    std::uint64_t nextMatchId() const { return nextMatchId_; }
    void setNextMatchId(std::uint64_t id) { nextMatchId_ = id; }

    bool canFillFok(const Order& aggressor) const;

    // Serialization for snapshots
    template <typename Func>
    void forEachOrder(Func&& func) const {
        orderPool_.forEach([&](SlotIndex slot, const Order& order) { func(order); });
    }

    template <typename Func>
    void forEachOrderInPriceTimeOrder(Func&& func) const {
        // Bids: from highest price to lowest price
        for (int wordIdx = static_cast<int>(bidOccupancy_.size()) - 1; wordIdx >= 0; --wordIdx) {
            std::uint64_t word = bidOccupancy_[static_cast<std::size_t>(wordIdx)];
            while (word != 0) {
                int bitIdx = 63 - __builtin_clzll(word);
                PriceOffset offset = static_cast<PriceOffset>(
                    static_cast<std::uint32_t>(wordIdx) * 64 + static_cast<std::uint32_t>(bitIdx));
                const PriceLevel& level = bidLevels_[offset];
                SlotIndex curr = level.head;
                while (curr != INVALID_SLOT) {
                    func(orderPool_[curr]);
                    curr = orderPool_[curr].next;
                }
                word &= ~(1ULL << bitIdx);
            }
        }
        // Asks: from lowest price to highest price
        for (std::size_t wordIdx = 0; wordIdx < askOccupancy_.size(); ++wordIdx) {
            std::uint64_t word = askOccupancy_[wordIdx];
            while (word != 0) {
                int bitIdx = __builtin_ctzll(word);
                PriceOffset offset = static_cast<PriceOffset>(
                    static_cast<std::uint32_t>(wordIdx) * 64 + static_cast<std::uint32_t>(bitIdx));
                const PriceLevel& level = askLevels_[offset];
                SlotIndex curr = level.head;
                while (curr != INVALID_SLOT) {
                    func(orderPool_[curr]);
                    curr = orderPool_[curr].next;
                }
                word &= ~(1ULL << bitIdx);
            }
        }
    }

    // Invariant checking
    bool checkInvariants(std::string& error) const;

    // Get order pool for testing
    const ObjectPool<Order>& pool() const { return orderPool_; }

    // Get price level
    const PriceLevel& getBidLevel(PriceOffset offset) const { return bidLevels_[offset]; }
    const PriceLevel& getAskLevel(PriceOffset offset) const { return askLevels_[offset]; }

    // Total quantity at all bid/ask levels
    std::uint64_t totalBidQuantity() const;
    std::uint64_t totalAskQuantity() const;

    // State digest
    std::uint64_t computeDigest() const;

   private:
    // Convert price to offset in level array
    PriceOffset priceToOffset(Price price) const {
        return static_cast<PriceOffset>((price - config_.minPrice) / config_.tickSize);
    }

    // Convert offset back to price
    Price offsetToPrice(PriceOffset offset) const {
        return config_.minPrice + static_cast<Price>(offset) * config_.tickSize;
    }

    // Check if price is valid
    bool isValidPrice(Price price) const {
        return price >= config_.minPrice && price <= config_.maxPrice &&
               (price - config_.minPrice) % config_.tickSize == 0;
    }

    // Find best price (bid: highest, ask: lowest)
    PriceOffset findBestBid() const;
    PriceOffset findBestAsk() const;

    // Order queue operations
    void enqueueOrder(SlotIndex orderSlot, PriceLevel& level);
    SlotIndex dequeueOrder(PriceLevel& level);
    void removeFromQueue(SlotIndex orderSlot, PriceLevel& level);

    // Matching
    struct PlannedFill {
        SlotIndex slot;
        PriceOffset offset;
        Quantity quantity;
    };
    bool buildFokPlan(const Order& aggressor, std::vector<PlannedFill>* plan) const;
    Result executeFokPlan(Order& aggressor);
    Result matchOrder(Order& aggressor);
    void applyFill(Order& aggressor, PriceLevel& level, SlotIndex slot, Quantity quantity,
                   Result& result);
    void clearEmptyOpposingLevel(Side aggressorSide, PriceOffset offset);

    // Self-trade prevention
    bool wouldSelfTrade(const Order& aggressor, const Order& passive) const;

    // Update level after order change
    void updateLevelAfterAdd(PriceLevel& level, const Order& order);
    void updateLevelAfterRemove(PriceLevel& level, const Order& order);
    void updateLevelAfterFill(PriceLevel& level, const Order& order, Quantity fillQty);

   private:
    std::vector<Match> matchBuffer_;
    std::vector<PlannedFill> fokPlan_;
    Config config_;
    std::uint32_t numPriceLevels_;

    // Order storage
    ObjectPool<Order> orderPool_;
    FixedRobinHoodMap<OrderKey, SlotIndex> orderIndex_;

    // Price levels (preallocated)
    std::vector<PriceLevel> bidLevels_;
    std::vector<PriceLevel> askLevels_;

    // Occupancy bitsets for finding best bid/ask
    std::vector<std::uint64_t> bidOccupancy_;
    std::vector<std::uint64_t> askOccupancy_;

    // Tracking
    PriceOffset bestBidOffset_ = INVALID_PRICE_OFFSET;
    PriceOffset bestAskOffset_ = INVALID_PRICE_OFFSET;

    // Match ID counter
    std::uint64_t nextMatchId_ = 1;
};

}  // namespace lockstep
