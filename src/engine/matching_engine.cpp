#include "lockstep/engine/matching_engine.hpp"
#include <algorithm>
#include <stdexcept>
#include "lockstep/common/stable_digest.hpp"

namespace lockstep {

MatchingEngine::MatchingEngine(const Config& config) : config_(config) {
    for (const auto& instr : config.instruments) {
        if (instr.id == INVALID_INSTRUMENT_ID)
            throw std::invalid_argument("Reserved instrument identifier");
        if (instrumentConfigs_.contains(instr.id) || instr.maxOrdersPerLevel == 0 ||
            instr.maxPriceLevels == 0 ||
            static_cast<std::uint64_t>(instr.maxOrdersPerLevel) * instr.maxPriceLevels > 1000000)
            throw std::invalid_argument("Invalid instrument capacity");
        instrumentConfigs_[instr.id] = instr;

        OrderBook::Config bookConfig;
        bookConfig.instrumentId = instr.id;
        bookConfig.minPrice = instr.minPrice;
        bookConfig.maxPrice = instr.maxPrice;
        bookConfig.tickSize = instr.tickSize;
        bookConfig.maxOrders = instr.maxOrdersPerLevel * instr.maxPriceLevels;

        books_[instr.id] = std::make_unique<OrderBook>(bookConfig);

        if (config.useReferenceBook) {
            refBooks_[instr.id] = std::make_unique<ReferenceBook>();
        }
    }
}

MatchingEngine::Result MatchingEngine::newOrder(const Order& order) {
    Result result;

    result.commandSeq = nextCommandSeq();
    // Check kill switch
    if (killSwitchActive_) {
        result.reason = RejectionReason::KillSwitchActive;
        return result;
    }

    // Find instrument
    auto it = books_.find(order.instrumentId);
    if (it == books_.end()) {
        result.reason = RejectionReason::UnknownInstrument;
        return result;
    }

    OrderBook& book = *it->second;

    // Sequence assigned before validation

    // Execute on optimized book
    Order mutableOrder = order;
    mutableOrder.engineSeq = result.commandSeq;
    mutableOrder.createTime = clock_.now();

    auto bookResult = book.newOrder(mutableOrder);

    if (!bookResult.success) {
        result.reason = bookResult.reason;
        return result;
    }

    result.success = true;
    result.matches = std::move(bookResult.matches);

    // Update statistics
    totalMatches_ += result.matches.size();

    // Update event sequence
    for (auto& match : result.matches) {
        match.timestamp = clock_.now();
        result.eventSeq = nextEventSeq();
    }

    // Also execute on reference book for differential testing
    if (config_.useReferenceBook) {
        auto refIt = refBooks_.find(order.instrumentId);
        if (refIt != refBooks_.end()) {
            Order refOrder = order;
            refIt->second->newOrder(refOrder);
        }
    }

    return result;
}

MatchingEngine::Result MatchingEngine::cancelOrder(ClientId clientId, OrderId orderId,
                                                   InstrumentId instrumentId) {
    Result result;
    result.commandSeq = nextCommandSeq();

    if (instrumentId == INVALID_INSTRUMENT_ID) {
        // Legacy cancellation identifies only the client/order pair. Scan
        // without mutation, and refuse ambiguity before choosing a book.
        for (const auto& [id, book] : books_) {
            if (!book->findOrder(clientId, orderId))
                continue;
            if (instrumentId != INVALID_INSTRUMENT_ID) {
                result.reason = RejectionReason::InvalidMessage;
                return result;
            }
            instrumentId = id;
        }
        if (instrumentId == INVALID_INSTRUMENT_ID) {
            result.reason = RejectionReason::OrderNotFound;
            return result;
        }
    }

    auto it = books_.find(instrumentId);
    if (it == books_.end()) {
        result.reason = RejectionReason::UnknownInstrument;
        return result;
    }
    auto bookResult = it->second->cancelOrder(clientId, orderId);
    result.success = bookResult.success;
    result.reason = bookResult.reason;

    if (config_.useReferenceBook) {
        auto refIt = refBooks_.find(instrumentId);
        if (refIt != refBooks_.end()) {
            refIt->second->cancelOrder(clientId, orderId);
        }
    }

    return result;
}

MatchingEngine::Result MatchingEngine::replaceOrder(ClientId clientId, OrderId oldOrderId,
                                                    OrderId newOrderId, InstrumentId instrumentId,
                                                    Price newPrice, Quantity newQuantity) {
    Result result;
    result.commandSeq = nextCommandSeq();

    // Replacement can add exposure or trade; keep only cancellation available while halted.
    if (killSwitchActive_) {
        result.reason = RejectionReason::KillSwitchActive;
        return result;
    }

    auto it = books_.find(instrumentId);
    if (it == books_.end()) {
        result.reason = RejectionReason::UnknownInstrument;
        return result;
    }

    auto bookResult =
        it->second->replaceOrder(clientId, oldOrderId, newOrderId, newPrice, newQuantity);
    result.success = bookResult.success;
    result.reason = bookResult.reason;
    result.matches = bookResult.matches;
    totalMatches_ += result.matches.size();
    for (auto& match : result.matches) {
        match.timestamp = clock_.now();
        result.eventSeq = nextEventSeq();
    }

    // The reference book models accepted matching operations, not the
    // optimized book's configured admission limits (such as the price grid).
    if (result.success && config_.useReferenceBook) {
        auto refIt = refBooks_.find(instrumentId);
        if (refIt != refBooks_.end()) {
            refIt->second->replaceOrder(clientId, oldOrderId, newOrderId, newPrice, newQuantity);
        }
    }

    return result;
}

std::uint32_t MatchingEngine::massCancel(ClientId clientId) {
    nextCommandSeq();
    std::uint32_t total = 0;

    for (auto& [id, book] : books_) {
        total += book->massCancel(clientId);

        if (config_.useReferenceBook) {
            auto refIt = refBooks_.find(id);
            if (refIt != refBooks_.end()) {
                refIt->second->massCancel(clientId);
            }
        }
    }

    return total;
}

void MatchingEngine::setKillSwitch(bool active) {
    killSwitchActive_ = active;
}

OrderBook* MatchingEngine::getBook(InstrumentId instrumentId) {
    auto it = books_.find(instrumentId);
    return (it != books_.end()) ? it->second.get() : nullptr;
}

const OrderBook* MatchingEngine::getBook(InstrumentId instrumentId) const {
    auto it = books_.find(instrumentId);
    return (it != books_.end()) ? it->second.get() : nullptr;
}

std::uint32_t MatchingEngine::totalOrderCount() const {
    std::uint32_t total = 0;
    for (const auto& [id, book] : books_) {
        total += book->orderCount();
    }
    return total;
}

std::uint64_t MatchingEngine::computeLegacyStateDigestV2() const {
    std::uint64_t digest = 0;

    // Hash instrument configs in order
    for (const auto& instr : config_.instruments) {
        digest ^= static_cast<std::uint64_t>(instr.id) * 0x9e3779b97f4a7c15ULL;
        digest ^= static_cast<std::uint64_t>(instr.tickSize) * 0xbf58476d1ce4e5b9ULL;
    }

    // Hash each book
    for (const auto& [id, book] : books_) {
        digest ^= book->computeDigest();
    }

    // Hash sequences
    digest ^= commandSeq_ * 0x94d049bb133111ebULL;
    digest ^= eventSeq_ * 0x9ddfea08eb382d69ULL;

    return digest;
}

std::uint64_t MatchingEngine::computeStateDigest() const {
    // A canonical sequence of instrument/config/book records prevents the
    // commutative XOR alias when a book moves between distinct instruments.
    // This is a deterministic diagnostic checksum, not a cryptographic hash.
    auto configs = config_.instruments;
    std::sort(configs.begin(), configs.end(),
              [](const auto& a, const auto& b) { return a.id < b.id; });
    StableDigest digest;
    digest.update(static_cast<std::uint64_t>(3));  // digest scheme
    digest.update(static_cast<std::uint64_t>(configs.size()));
    for (const auto& instr : configs) {
        const auto& book = *books_.at(instr.id);
        digest.update(static_cast<std::uint64_t>(instr.id));
        digest.update(static_cast<std::uint64_t>(instr.minPrice));
        digest.update(static_cast<std::uint64_t>(instr.maxPrice));
        digest.update(static_cast<std::uint64_t>(instr.tickSize));
        digest.update(static_cast<std::uint64_t>(instr.maxOrdersPerLevel));
        digest.update(static_cast<std::uint64_t>(instr.maxPriceLevels));
        digest.update(static_cast<std::uint64_t>(instr.maxQuantity));
        digest.update(static_cast<std::uint64_t>(book.orderCount()));
        digest.update(book.computeDigest());
        digest.update(book.nextMatchId());
    }
    digest.update(commandSeq_);
    digest.update(eventSeq_);
    digest.update(totalMatches_);
    digest.update(static_cast<std::uint8_t>(killSwitchActive_));
    return digest.finalize();
}

std::uint64_t MatchingEngine::computeSnapshotDigestV4() const {
    // This digest describes the durable engine image, including the virtual
    // clock and each serialized order's original metadata. Internal pool
    // indexes and list links are deliberately excluded because restore
    // reconstructs them. The canonical traversal preserves price-time order.
    auto configs = config_.instruments;
    std::sort(configs.begin(), configs.end(),
              [](const auto& a, const auto& b) { return a.id < b.id; });
    StableDigest digest;
    digest.update(static_cast<std::uint64_t>(4));
    digest.update(static_cast<std::uint64_t>(configs.size()));
    for (const auto& instr : configs) {
        const auto& book = *books_.at(instr.id);
        digest.update(static_cast<std::uint64_t>(instr.id));
        digest.update(static_cast<std::uint64_t>(instr.minPrice));
        digest.update(static_cast<std::uint64_t>(instr.maxPrice));
        digest.update(static_cast<std::uint64_t>(instr.tickSize));
        digest.update(static_cast<std::uint64_t>(instr.maxOrdersPerLevel));
        digest.update(static_cast<std::uint64_t>(instr.maxPriceLevels));
        digest.update(static_cast<std::uint64_t>(instr.maxQuantity));
        digest.update(book.nextMatchId());
        digest.update(static_cast<std::uint64_t>(book.orderCount()));
        book.forEachOrderInPriceTimeOrder([&](const Order& order) {
            digest.update(static_cast<std::uint64_t>(order.instrumentId));
            digest.update(static_cast<std::uint64_t>(order.clientId));
            digest.update(order.orderId);
            digest.update(static_cast<std::uint64_t>(order.side));
            digest.update(static_cast<std::uint64_t>(order.tif));
            digest.update(static_cast<std::uint64_t>(order.status));
            digest.update(static_cast<std::uint64_t>(order.price));
            digest.update(static_cast<std::uint64_t>(order.quantity));
            digest.update(static_cast<std::uint64_t>(order.executedQuantity));
            digest.update(order.clientSeq);
            digest.update(order.engineSeq);
            digest.update(order.createTime);
            digest.update(order.updateTime);
        });
    }
    digest.update(clock_.now());
    digest.update(commandSeq_);
    digest.update(eventSeq_);
    digest.update(totalMatches_);
    digest.update(static_cast<std::uint8_t>(killSwitchActive_));
    return digest.finalize();
}

bool MatchingEngine::verifyAgainstReference(std::string& error) const {
    if (!config_.useReferenceBook) {
        error = "Reference book disabled";
        return false;
    }

    for (const auto& [id, book] : books_) {
        auto refIt = refBooks_.find(id);
        if (refIt == refBooks_.end())
            continue;

        if (book->orderCount() != refIt->second->orderCount()) {
            error = "Order count mismatch for instrument " + std::to_string(id);
            return false;
        }

        if (book->computeDigest() != refIt->second->computeDigest()) {
            error = "State digest mismatch for instrument " + std::to_string(id);
            return false;
        }
    }

    return true;
}

bool MatchingEngine::checkInvariants(std::string& error) const {
    for (const auto& [id, book] : books_) {
        if (!book->checkInvariants(error)) {
            error = "Instrument " + std::to_string(id) + ": " + error;
            return false;
        }
    }

    return true;
}

void MatchingEngine::reset() {
    for (auto& [id, book] : books_) {
        book->clear();
    }
    for (auto& [id, refBook] : refBooks_) {
        refBook->clear();
    }
    commandSeq_ = 1;
    eventSeq_ = 1;
    clock_.reset();
    totalMatches_ = 0;
    killSwitchActive_ = false;
}

void MatchingEngine::swapState(MatchingEngine& other) {
    books_.swap(other.books_);
    refBooks_.swap(other.refBooks_);
    std::swap(commandSeq_, other.commandSeq_);
    std::swap(eventSeq_, other.eventSeq_);
    std::swap(killSwitchActive_, other.killSwitchActive_);
    std::swap(totalMatches_, other.totalMatches_);
    const auto time = clock_.now();
    clock_.set(other.clock_.now());
    other.clock_.set(time);
}

bool MatchingEngine::installOrder(const Order& order) {
    auto it = books_.find(order.instrumentId);
    if (it == books_.end()) {
        return false;
    }
    if (!it->second->installOrder(order)) {
        return false;
    }
    if (config_.useReferenceBook) {
        auto refIt = refBooks_.find(order.instrumentId);
        if (refIt != refBooks_.end()) {
            refIt->second->installOrder(order);
        }
    }
    return true;
}

std::vector<InstrumentConfig> MatchingEngine::instrumentConfigs() const {
    return config_.instruments;
}

const InstrumentConfig* MatchingEngine::getInstrumentConfig(InstrumentId instrumentId) const {
    auto it = instrumentConfigs_.find(instrumentId);
    return (it != instrumentConfigs_.end()) ? &it->second : nullptr;
}

}  // namespace lockstep
