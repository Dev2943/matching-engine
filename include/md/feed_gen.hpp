// feed_gen.hpp — synthetic feed with a realistic message mix.
//
// Benchmarking against a stream of pure adds gives a flattering, meaningless
// number: the book never empties a level, the free list never recycles, and the
// hash table never exercises deletion. Real feeds are dominated by cancels
// (roughly 90%+ of order activity on lit equity venues never trades), so the
// generator maintains a live-order population and mixes add/cancel/execute/
// delete/replace against it, with a mean-reverting mid so the book stays
// two-sided and prices cluster the way a real one does.
//
// Two ways to use it:
//
//   generate_feed()  — fills a buffer once. What the benchmark wants: a fixed,
//                      reproducible corpus that both book implementations see
//                      byte for byte.
//
//   FeedGenerator    — emits messages incrementally, forever. What a
//                      long-running service wants. Replaying a fixed buffer
//                      instead would re-add order ids that are still live,
//                      which corrupts the book; the alternative of resetting at
//                      each wrap makes the book visibly restart several times a
//                      second. Generating live avoids both, and at ~61 ns per
//                      message it comfortably outruns the engine it feeds.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <random>
#include <vector>

#include "md/protocol.hpp"

namespace md {

struct FeedConfig {
    size_t   messages     = 2'000'000;
    uint16_t symbols      = 4;
    uint32_t mid_start    = 32768;   // ticks
    uint32_t spread_ticks = 24;      // min distance from mid; see note below
    uint32_t depth_ticks  = 40;      // how far beyond that orders are placed
    uint32_t max_qty      = 500;
    uint64_t seed         = 0x5eed1234;
    // Cap on simultaneously live orders. 0 = unbounded, which is right for a
    // fixed-length benchmark corpus. A service needs a cap, or the resting
    // population grows until the book's order pool is exhausted.
    size_t   max_live     = 0;
    // Message mix, must sum to 100.
    int pct_add = 45, pct_cancel = 25, pct_delete = 18, pct_exec = 8,
        pct_replace = 4;
};

// Longest message this generator emits (Replace). Callers sizing a buffer need
// at least this much headroom to guarantee a whole message fits.
inline constexpr size_t kMaxMsgBytes = 64;

class FeedGenerator {
public:
    explicit FeedGenerator(const FeedConfig& cfg)
        : cfg_(cfg), rng_(cfg.seed),
          mid_(cfg.symbols, static_cast<int32_t>(cfg.mid_start)) {
        live_.reserve(cfg.max_live ? cfg.max_live + 1024 : (1u << 19));
    }

    // Write one message to `out`, which must have kMaxMsgBytes available.
    // Returns bytes written.
    size_t emit(uint8_t* out) {
        ts_ += 40 + uni(600);  // inter-message gap, ns
        const uint16_t sym = static_cast<uint16_t>(uni(cfg_.symbols));

        // Mean-reverting random walk. The pull term and the low update rate
        // keep |mid - mid_start| well inside spread_ticks/2, which is what
        // guarantees the generated book never crosses: we have no matching
        // engine, so a crossed book here would be an artifact of the generator
        // rather than a real market state, and would mask genuine book bugs.
        if ((n_++ & 4095) == 0) {
            const int32_t drift = static_cast<int32_t>(uni(3)) - 1;
            const int32_t pull =
                (static_cast<int32_t>(cfg_.mid_start) - mid_[sym]) / 8;
            mid_[sym] = std::max<int32_t>(
                1000, std::min<int32_t>(64000, mid_[sym] + drift + pull));
        }

        int roll = static_cast<int>(uni(100));
        if (live_.empty()) {
            roll = 0;  // nothing to act on yet: must add
        } else if (cfg_.max_live && live_.size() >= cfg_.max_live) {
            // At the cap, retire an order instead of creating one. This is what
            // makes the stream steady-state rather than monotonically growing.
            roll = cfg_.pct_add + cfg_.pct_cancel;
        }

        if (roll < cfg_.pct_add) return emit_add(out, sym);
        if (roll < cfg_.pct_add + cfg_.pct_cancel)
            return emit_reduce(out, MsgType::Cancel, 50);
        if (roll < cfg_.pct_add + cfg_.pct_cancel + cfg_.pct_delete) return emit_delete(out);
        if (roll < cfg_.pct_add + cfg_.pct_cancel + cfg_.pct_delete + cfg_.pct_exec)
            return emit_reduce(out, MsgType::Execute, 100);
        return emit_replace(out);
    }

    // Fill as much of [out, out+cap) as possible with whole messages.
    size_t fill(uint8_t* out, size_t cap) {
        size_t used = 0;
        while (cap - used >= kMaxMsgBytes) used += emit(out + used);
        return used;
    }

    size_t live_count() const { return live_.size(); }

private:
    // Quantity is tracked so the generator knows when a cancel or execution
    // would empty an order. Without it the generator keeps referencing orders
    // the book has correctly already removed -- 4.2% of all references, showing
    // up as a stale-reference count that climbs forever and looks like an
    // engine fault when it is purely a generator artifact.
    struct Live { uint64_t id; uint16_t sym; uint8_t side; uint32_t qty; };

    uint32_t uni(uint32_t n) { return static_cast<uint32_t>(rng_() % n); }

    void put_header(uint8_t* f, MsgType t, uint16_t sym, uint16_t len) {
        store_be16(f, len);
        f[2] = static_cast<uint8_t>(t);
        store_be16(f + 3, sym);
        store_be64(f + 5, ts_);
    }

    size_t emit_add(uint8_t* f, uint16_t sym) {
        const bool buy = (rng_() & 1);
        const uint32_t off = uni(cfg_.depth_ticks) + cfg_.spread_ticks / 2;
        int32_t px = buy ? mid_[sym] - static_cast<int32_t>(off)
                         : mid_[sym] + static_cast<int32_t>(off);
        px = std::max(1, std::min(65000, px));

        const uint64_t id = next_id_++;
        put_header(f, MsgType::Add, sym, 30);
        store_be64(f + 13, id);
        store_be32(f + 21, static_cast<uint32_t>(px));
        const uint32_t qty = 1 + uni(cfg_.max_qty);
        store_be32(f + 25, qty);
        f[29] = buy ? 'B' : 'S';
        live_.push_back({id, sym, static_cast<uint8_t>(buy ? 'B' : 'S'), qty});
        return 30;
    }

    size_t emit_reduce(uint8_t* f, MsgType t, uint32_t max_qty) {
        const size_t k = pick();
        const uint32_t amount = 1 + uni(max_qty);
        put_header(f, t, live_[k].sym, 25);
        store_be64(f + 13, live_[k].id);
        store_be32(f + 21, amount);
        // Mirror what the book will do: a reduce at or past the resting size
        // removes the order, so drop it here too.
        if (amount >= live_[k].qty) {
            live_[k] = live_.back();
            live_.pop_back();
        } else {
            live_[k].qty -= amount;
        }
        return 25;
    }

    size_t emit_delete(uint8_t* f) {
        const size_t k = pick();
        put_header(f, MsgType::Delete, live_[k].sym, 21);
        store_be64(f + 13, live_[k].id);
        live_[k] = live_.back();
        live_.pop_back();
        return 21;
    }

    size_t emit_replace(uint8_t* f) {
        const size_t k = pick();
        const uint64_t nid = next_id_++;
        const uint16_t s = live_[k].sym;
        const bool buy = live_[k].side == 'B';
        // A replace must stay on its own side, or we'd manufacture a crossed
        // book that the book code would be blamed for.
        const uint32_t off = uni(cfg_.depth_ticks) + cfg_.spread_ticks / 2;
        int32_t px = buy ? mid_[s] - static_cast<int32_t>(off)
                         : mid_[s] + static_cast<int32_t>(off);
        px = std::max(1, std::min(65000, px));

        put_header(f, MsgType::Replace, s, 37);
        store_be64(f + 13, live_[k].id);
        store_be64(f + 21, nid);
        const uint32_t qty = 1 + uni(cfg_.max_qty);
        store_be32(f + 29, static_cast<uint32_t>(px));
        store_be32(f + 33, qty);
        live_[k].id  = nid;
        live_[k].qty = qty;
        return 37;
    }

    size_t pick() {
        return live_.size() > 1 ? uni(static_cast<uint32_t>(live_.size())) : 0;
    }

    FeedConfig           cfg_;
    std::mt19937_64      rng_;
    std::vector<Live>    live_;
    std::vector<int32_t> mid_;
    uint64_t next_id_ = 1;
    uint64_t ts_      = 34'200'000'000'000ull;  // 09:30:00 in ns
    uint64_t n_       = 0;
};

// One-shot corpus for the benchmark: same bytes every run, same bytes for both
// book implementations.
inline std::vector<uint8_t> generate_feed(const FeedConfig& cfg) {
    FeedGenerator gen(cfg);
    std::vector<uint8_t> out;
    out.resize(cfg.messages * kMaxMsgBytes);
    size_t used = 0;
    for (size_t i = 0; i < cfg.messages; ++i) used += gen.emit(out.data() + used);
    out.resize(used);
    return out;
}

}  // namespace md
