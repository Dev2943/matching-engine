// order_index.hpp — order_id -> pool slot, without touching the allocator.
//
// std::unordered_map is disqualified on the hot path for three reasons: a node
// allocation per insert, a pointer chase per lookup, and a free() per erase.
// Order lifetimes on a real feed are dominated by add/cancel churn, so this map
// is hit twice per message.
//
// Open addressing with linear probing keeps every probe in the same cache line
// or the next one. Deletion uses backward-shift rather than tombstones, so the
// table never degrades under churn — which matters because add/cancel traffic
// means we erase roughly as often as we insert, forever.
#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

#include "md/huge_alloc.hpp"

namespace md {

class OrderIndex {
public:
    static constexpr uint32_t kNil = UINT32_MAX;

    // Key and value live in the same 16-byte entry. Held as two parallel
    // arrays this cost two cache misses per probe -- the key array and the
    // value array land on different lines, and we always need both.
    struct Entry {
        uint64_t key;  // 0 == empty slot; order id 0 is reserved
        uint32_t val;
        uint32_t _pad;
    };
    static_assert(sizeof(Entry) == 16, "4 entries per cache line");

    explicit OrderIndex(size_t capacity_pow2)
        : tab_(capacity_pow2, Entry{0, kNil, 0}),
          mask_(capacity_pow2 - 1),
          size_(0) {}

    // Returns kNil if absent. order_id 0 is reserved as the empty sentinel.
    uint32_t find(uint64_t key) const noexcept {
        size_t i = hash(key) & mask_;
        while (tab_[i].key != 0) {
            if (tab_[i].key == key) return tab_[i].val;
            i = (i + 1) & mask_;   // linear probe: next entry is usually the
        }                          // same cache line
        return kNil;
    }

    void insert(uint64_t key, uint32_t val) noexcept {
        size_t i = hash(key) & mask_;
        while (tab_[i].key != 0) {
            if (tab_[i].key == key) { tab_[i].val = val; return; }
            i = (i + 1) & mask_;
        }
        tab_[i].key = key;
        tab_[i].val = val;
        ++size_;
    }

    bool erase(uint64_t key) noexcept {
        size_t i = hash(key) & mask_;
        while (tab_[i].key != 0) {
            if (tab_[i].key == key) break;
            i = (i + 1) & mask_;
        }
        if (tab_[i].key == 0) return false;

        // Backward-shift: pull up any element whose ideal slot is at or before
        // the hole, so no probe chain is ever broken.
        size_t j = i;
        for (;;) {
            i = (i + 1) & mask_;
            if (tab_[i].key == 0) break;
            const size_t k = hash(tab_[i].key) & mask_;
            const bool in_range = (j < i) ? (k > j && k <= i)
                                          : (k > j || k <= i);
            if (in_range) continue;  // element is fine where it is
            tab_[j] = tab_[i];
            j = i;
        }
        tab_[j] = Entry{0, kNil, 0};
        --size_;
        return true;
    }

    void clear() noexcept {
        std::fill(tab_.begin(), tab_.end(), Entry{0, kNil, 0});
        size_ = 0;
    }

    size_t size() const noexcept { return size_; }
    double load_factor() const noexcept {
        return static_cast<double>(size_) / static_cast<double>(tab_.size());
    }

private:
    // splitmix64 finalizer — sequential exchange order ids would otherwise
    // cluster into one long probe chain.
    static uint64_t hash(uint64_t x) noexcept {
        x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ull;
        x ^= x >> 27; x *= 0x94d049bb133111ebull;
        x ^= x >> 31;
        return x;
    }

    HugeVector<Entry> tab_;   // huge pages: this array is pure random access
    size_t            mask_;
    size_t            size_;
};

}  // namespace md
