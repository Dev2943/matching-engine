// price_bitmap.hpp — constant-time best bid / best ask.
//
// The naive book keeps a std::map<price, Level> and reads begin(). That's a
// pointer chase through a red-black tree: 3-4 dependent cache misses on the
// hottest read in the system, and rebalancing on every level create/destroy.
//
// Instead: prices are ticks in a dense [0, 65536) range, and occupancy is a
// three-level bitmap summary.
//
//   L1: 1024 words x 64 bits = 65536 price ticks
//   L2:   16 words x 64 bits = 1024 L1 words   (bit set => that L1 word != 0)
//   L3:    1 word  x 16 bits =   16 L2 words
//
// max() and min() are three dependent loads and three CLZ/CTZ instructions —
// no branches, no tree, and the whole L2+L3 summary is 136 bytes, so it lives
// in L1d permanently. The 512KB L1 bitmap is touched only at the word the
// answer is in.
#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

namespace md {

class PriceBitmap {
public:
    static constexpr uint32_t kBits    = 1u << 16;  // 65536 tick levels
    static constexpr uint32_t kL1Words = kBits / 64;      // 1024
    static constexpr uint32_t kL2Words = kL1Words / 64;   // 16

    PriceBitmap() : l1_(kL1Words, 0), l2_(kL2Words, 0), l3_(0) {}

    void set(uint32_t price) noexcept {
        const uint32_t w1 = price >> 6;
        l1_[w1] |= 1ull << (price & 63);
        const uint32_t w2 = w1 >> 6;
        l2_[w2] |= 1ull << (w1 & 63);
        l3_ |= 1ull << w2;
    }

    // Only called when the level empties, so the summary cascade is rare.
    void clear(uint32_t price) noexcept {
        const uint32_t w1 = price >> 6;
        l1_[w1] &= ~(1ull << (price & 63));
        if (l1_[w1]) return;

        const uint32_t w2 = w1 >> 6;
        l2_[w2] &= ~(1ull << (w1 & 63));
        if (l2_[w2]) return;

        l3_ &= ~(1ull << w2);
    }

    bool test(uint32_t price) const noexcept {
        return (l1_[price >> 6] >> (price & 63)) & 1ull;
    }

    bool empty() const noexcept { return l3_ == 0; }

    // Highest occupied tick, or -1. This is the best bid.
    int32_t max() const noexcept {
        if (l3_ == 0) return -1;
        const uint32_t i3 = 63u - __builtin_clzll(l3_);
        const uint32_t i2 = (i3 << 6) + (63u - __builtin_clzll(l2_[i3]));
        return static_cast<int32_t>((i2 << 6) +
                                    (63u - __builtin_clzll(l1_[i2])));
    }

    // Lowest occupied tick, or -1. This is the best ask.
    int32_t min() const noexcept {
        if (l3_ == 0) return -1;
        const uint32_t i3 = __builtin_ctzll(l3_);
        const uint32_t i2 = (i3 << 6) + __builtin_ctzll(l2_[i3]);
        return static_cast<int32_t>((i2 << 6) + __builtin_ctzll(l1_[i2]));
    }

    // Next occupied tick strictly below `price` — for walking depth.
    int32_t prev_below(uint32_t price) const noexcept {
        if (price == 0) return -1;
        const uint32_t p   = price - 1;
        uint32_t       w1  = p >> 6;
        const uint32_t bit = p & 63;
        const uint64_t keep =
            (bit == 63) ? ~0ull : ((1ull << (bit + 1)) - 1);
        uint64_t m = l1_[w1] & keep;
        if (m) return static_cast<int32_t>((w1 << 6) + 63u - __builtin_clzll(m));
        while (w1 > 0) {
            --w1;
            if (l1_[w1])
                return static_cast<int32_t>((w1 << 6) + 63u -
                                            __builtin_clzll(l1_[w1]));
        }
        return -1;
    }

    // Next occupied tick strictly above `price`.
    int32_t next_above(uint32_t price) const noexcept {
        if (price + 1 >= kBits) return -1;
        uint32_t w1 = price >> 6;
        const uint32_t bit = price & 63;
        uint64_t m = (bit == 63) ? 0ull : (l1_[w1] & ~((1ull << (bit + 1)) - 1));
        if (m) return static_cast<int32_t>((w1 << 6) + __builtin_ctzll(m));
        for (++w1; w1 < kL1Words; ++w1) {
            if (l1_[w1])
                return static_cast<int32_t>((w1 << 6) + __builtin_ctzll(l1_[w1]));
        }
        return -1;
    }

    void reset() noexcept {
        std::fill(l1_.begin(), l1_.end(), 0ull);
        std::fill(l2_.begin(), l2_.end(), 0ull);
        l3_ = 0;
    }

private:
    std::vector<uint64_t> l1_;
    std::vector<uint64_t> l2_;
    uint64_t              l3_;
};

}  // namespace md
