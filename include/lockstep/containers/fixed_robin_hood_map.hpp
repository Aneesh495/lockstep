#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <stdexcept>
#include "lockstep/common/types.hpp"

namespace lockstep {

// Fixed-capacity Robin Hood hash table
// Uses backward-shift deletion for good cache performance
// Zero heap allocations after initialization
// Key type: pair<ClientId, OrderId> for order lookup

struct OrderKey {
    ClientId clientId;
    OrderId orderId;

    bool operator==(const OrderKey& other) const {
        return clientId == other.clientId && orderId == other.orderId;
    }

    bool operator!=(const OrderKey& other) const { return !(*this == other); }
};

// Hash function for OrderKey
struct OrderKeyHash {
    std::uint64_t operator()(const OrderKey& key) const {
        // FNV-1a hash
        std::uint64_t h = 14695981039346656037ULL;
        h ^= key.clientId;
        h *= 1099511628211ULL;
        h ^= key.orderId;
        h *= 1099511628211ULL;
        return h;
    }
};

template <typename Key, typename Value, typename Hash = OrderKeyHash>
class FixedRobinHoodMap {
   public:
    struct Entry {
        Key key;
        Value value;
        std::uint32_t distance;  // Distance from ideal position
        bool occupied;

        Entry() : distance(0), occupied(false) {}
    };

    explicit FixedRobinHoodMap(std::uint32_t capacity = 1024)
        : capacity_(checkedCapacity(capacity)),
          mask_(capacity_ - 1),
          size_(0),
          entries_(new Entry[capacity_]()) {}

    ~FixedRobinHoodMap() { delete[] entries_; }

    // Non-copyable, movable
    FixedRobinHoodMap(const FixedRobinHoodMap&) = delete;
    FixedRobinHoodMap& operator=(const FixedRobinHoodMap&) = delete;

    FixedRobinHoodMap(FixedRobinHoodMap&& other) noexcept
        : capacity_(other.capacity_),
          mask_(other.mask_),
          size_(other.size_),
          entries_(other.entries_) {
        other.entries_ = nullptr;
        other.size_ = 0;
    }

    // Insert or update a key-value pair
    // Returns false if a new key cannot fit
    bool insert(const Key& key, const Value& value) {
        if (size_ >= capacity_) {
            const auto existing = findPosition(key);
            if (!existing)
                return false;
            entries_[*existing].value = value;
            return true;
        }

        std::uint64_t hash = Hash{}(key);
        std::uint32_t pos = static_cast<std::uint32_t>(hash & mask_);
        std::uint32_t distance = 0;

        Entry newEntry;
        newEntry.key = key;
        newEntry.value = value;
        newEntry.distance = 0;
        newEntry.occupied = true;

        // Robin Hood insertion: place entry at its ideal position,
        // displacing entries that have traveled less distance
        for (std::uint32_t probes = 0; probes < capacity_; ++probes) {
            Entry& current = entries_[pos];

            if (!current.occupied) {
                // Found empty slot
                newEntry.distance = distance;
                current = newEntry;
                ++size_;
                return true;
            }

            // Check for duplicate key
            if (current.key == key) {
                current.value = value;
                return true;
            }

            // Robin Hood: if current entry has traveled less, swap
            if (current.distance < distance) {
                Entry temp = current;
                newEntry.distance = distance;
                current = newEntry;
                newEntry = temp;
                distance = temp.distance;
            }

            ++pos;
            pos &= mask_;
            ++distance;
        }
        return false;
    }

    // Find a value by key
    std::optional<Value> find(const Key& key) const {
        const auto pos = findPosition(key);
        return pos ? std::optional<Value>{entries_[*pos].value} : std::nullopt;
    }

    // Check if key exists
    bool contains(const Key& key) const { return find(key).has_value(); }

    // Erase a key
    // Uses backward-shift deletion
    bool erase(const Key& key) {
        const auto found = findPosition(key);
        if (!found)
            return false;
        std::uint32_t pos = *found;

        // Backward-shift deletion
        std::uint32_t next = (pos + 1) & mask_;

        for (std::uint32_t moved = 0;
             moved + 1 < capacity_ && entries_[next].occupied && entries_[next].distance > 0;
             ++moved) {
            Entry& current = entries_[pos];
            current = entries_[next];
            current.distance -= 1;

            pos = next;
            next = (pos + 1) & mask_;
        }

        entries_[pos].occupied = false;
        entries_[pos].distance = 0;
        --size_;
        return true;
    }

    // Get or insert a value
    Value& operator[](const Key& key) {
        if (const auto pos = findPosition(key))
            return entries_[*pos].value;
        if (!insert(key, Value{}))
            throw std::overflow_error("Robin Hood map is full");
        // Insertion may have placed the new key before its final empty slot.
        // Locate the actual entry instead of returning a displaced value.
        return entries_[*findPosition(key)].value;
    }

    // Capacity and size
    std::uint32_t capacity() const { return capacity_; }
    std::uint32_t size() const { return size_; }
    bool empty() const { return size_ == 0; }
    float loadFactor() const { return static_cast<float>(size_) / capacity_; }

    // Clear all entries
    void clear() {
        for (std::uint32_t i = 0; i < capacity_; ++i) {
            entries_[i].occupied = false;
            entries_[i].distance = 0;
        }
        size_ = 0;
    }

    // Iterate over all entries
    template <typename Func>
    void forEach(Func&& func) const {
        for (std::uint32_t i = 0; i < capacity_; ++i) {
            if (entries_[i].occupied) {
                func(entries_[i].key, entries_[i].value);
            }
        }
    }

    // Verify integrity (for testing)
    bool verifyIntegrity() const {
        std::uint32_t count = 0;

        for (std::uint32_t i = 0; i < capacity_; ++i) {
            const Entry& entry = entries_[i];

            if (entry.occupied) {
                ++count;

                // Check distance
                std::uint64_t hash = Hash{}(entry.key);
                std::uint32_t idealPos = static_cast<std::uint32_t>(hash & mask_);
                std::uint32_t distance = (i - idealPos + capacity_) & mask_;

                if (entry.distance != distance) {
                    return false;
                }
            }
        }

        return count == size_;
    }

   private:
    static std::uint32_t checkedCapacity(std::uint32_t capacity) {
        if (capacity == 0 || (capacity & (capacity - 1)) != 0)
            throw std::invalid_argument("Robin Hood capacity must be a nonzero power of two");
        return capacity;
    }

    std::optional<std::uint32_t> findPosition(const Key& key) const {
        const auto hash = Hash{}(key);
        auto pos = static_cast<std::uint32_t>(hash & mask_);
        for (std::uint32_t distance = 0; distance < capacity_; ++distance) {
            const Entry& current = entries_[pos];
            if (!current.occupied || current.distance < distance)
                return std::nullopt;
            if (current.key == key)
                return pos;
            pos = (pos + 1) & mask_;
        }
        return std::nullopt;
    }

    std::uint32_t capacity_;
    std::uint32_t mask_;
    std::uint32_t size_;
    Entry* entries_;
};

}  // namespace lockstep
