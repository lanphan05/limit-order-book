#pragma once

// FlatIndex: order id -> pool slot, as one open-addressing hash table (Stage 3, step 3b).
//
// Replaces std::unordered_map<OrderId, Locator>, which allocates one node per order and costs a
// pointer hop per lookup. Here every entry lives in one array of 16-byte slots:
//   - linear probing, power-of-two capacity, load factor at most 1/2;
//   - Fibonacci hashing of the 64-bit id (ITCH order refs are close to sequential, so the
//     multiply spreads neighbours across the table);
//   - deletion by backward shift, so there are no tombstones and lookups never slow down as
//     orders come and go all day.
// Growth happens only in reserve_one(), so insert() never allocates and never throws; callers
// reserve first, before they change anything else.

#include <cstddef>
#include <cstdint>
#include <vector>

#include "orderbook/types.hpp"

namespace ob::detail {

class FlatIndex {
  public:
    static constexpr std::uint32_t kNone = UINT32_MAX;

    std::size_t size() const { return size_; }
    std::size_t capacity() const { return slots_.size(); }

    // The value stored for `key`, or kNone.
    std::uint32_t find(OrderId key) const {
        if (size_ == 0) return kNone;
        for (std::size_t i = home(key);; i = (i + 1) & mask_) {
            const Slot& s = slots_[i];
            if (s.value == kNone) return kNone;
            if (s.key == key) return s.value;
        }
    }
    bool contains(OrderId key) const { return find(key) != kNone; }

    // Makes room for one more entry (may allocate and throw; changes nothing else).
    void reserve_one() {
        if ((size_ + 1) * 2 > slots_.size()) rehash(slots_.empty() ? 16 : slots_.size() * 2);
    }

    // Inserts key -> value. Precondition: reserve_one() since the last insert, and `key` absent.
    void insert(OrderId key, std::uint32_t value) {
        std::size_t i = home(key);
        while (slots_[i].value != kNone) i = (i + 1) & mask_;
        slots_[i] = Slot{key, value};
        ++size_;
    }

    // Removes `key`. Returns false if it was absent.
    bool erase(OrderId key) {
        if (size_ == 0) return false;
        std::size_t i = home(key);
        while (true) {
            if (slots_[i].value == kNone) return false;
            if (slots_[i].key == key) break;
            i = (i + 1) & mask_;
        }
        // Backward shift: pull later entries of the probe run into the hole when their home
        // position is at or before it, so every remaining key stays reachable from its home.
        std::size_t j = i;
        while (true) {
            j = (j + 1) & mask_;
            if (slots_[j].value == kNone) break;
            const std::size_t h = home(slots_[j].key);
            if (((j - h) & mask_) >= ((j - i) & mask_)) {
                slots_[i] = slots_[j];
                i = j;
            }
        }
        slots_[i] = Slot{};
        --size_;
        return true;
    }

    // Changes the value stored for an existing key. Returns false if the key is absent.
    bool assign(OrderId key, std::uint32_t value) {
        if (size_ == 0) return false;
        for (std::size_t i = home(key);; i = (i + 1) & mask_) {
            Slot& s = slots_[i];
            if (s.value == kNone) return false;
            if (s.key == key) {
                s.value = value;
                return true;
            }
        }
    }

    void clear() {
        slots_.clear();
        size_ = 0;
        mask_ = 0;
        shift_ = 64;
    }

  private:
    struct Slot {
        OrderId key = 0;
        std::uint32_t value = kNone;  // kNone marks an empty slot
    };

    std::size_t home(OrderId key) const {
        return static_cast<std::size_t>((key * 0x9E3779B97F4A7C15ull) >> shift_) & mask_;
    }

    void rehash(std::size_t new_capacity) {
        std::vector<Slot> old(new_capacity);
        old.swap(slots_);
        mask_ = new_capacity - 1;
        shift_ = 64;
        for (std::size_t c = new_capacity; c > 1; c >>= 1) --shift_;
        size_ = 0;
        for (const Slot& s : old) {
            if (s.value != kNone) insert(s.key, s.value);
        }
    }

    std::vector<Slot> slots_;
    std::size_t size_ = 0;
    std::size_t mask_ = 0;
    unsigned shift_ = 64;  // 64 - log2(capacity)
};

}  // namespace ob::detail
