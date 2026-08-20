// order_book.hpp — price-time priority limit order book.
//
// Every operation is O(1) with no allocation after construction:
//   add     — pool alloc, tail-append to the level's FIFO, bitmap set
//   cancel  — index lookup, qty decrement
//   delete  — index lookup, unlink, pool free, bitmap clear if level emptied
//   replace — delete + add (correct: a replace loses time priority)
//   best    — three loads and a CLZ (see price_bitmap.hpp)
//
// Time priority is an intrusive doubly-linked list threaded through the order
// pool. "Intrusive" is the whole point: the links live inside the Order struct
// that we already had to touch, so unlinking costs no extra cache misses.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

#include "md/huge_alloc.hpp"
#include "md/order_index.hpp"
#include "md/price_bitmap.hpp"
#include "md/protocol.hpp"

namespace md {

constexpr uint32_t kNil = UINT32_MAX;  // kMaxSymbols lives in protocol.hpp

struct Order {
    uint64_t id;
    uint32_t price;
    uint32_t qty;
    uint32_t next;  // pool slot, FIFO within price level
    uint32_t prev;
    uint16_t symbol;
    uint8_t  side;   // 'B' | 'S'
    uint8_t  live;
    // Owning account, for self-match prevention. The fields above total 28
    // bytes and the struct was already padded to 32, so this occupies padding
    // that existed anyway: Order stays exactly 32 bytes, two per cache line,
    // and the feed-handler path pays nothing for a field it never reads. A
    // parallel side array would have cost an extra cache line per fill.
    uint32_t account;
};
static_assert(sizeof(Order) == 32, "Order must stay 32 bytes: 2 per cache line");

struct Level {
    uint64_t qty;    // aggregate displayed size
    uint32_t count;  // resting orders
    uint32_t head;   // oldest — first to fill
    uint32_t tail;   // newest
};

struct TopOfBook {
    uint64_t seq;
    uint64_t exch_ts;
    int32_t  bid_px;   // -1 when the side is empty
    int32_t  ask_px;
    uint64_t bid_qty;
    uint64_t ask_qty;
    uint16_t symbol;
    uint16_t _pad[3];
};

class OrderBook {
public:
    explicit OrderBook(size_t max_orders = 1u << 20,
                       uint16_t num_symbols = kMaxSymbols)
        : pool_(max_orders),
          index_(round_up_pow2(max_orders * 2)),
          num_symbols_(num_symbols > kMaxSymbols ? kMaxSymbols : num_symbols) {
        // Free list: every slot chained through `next`.
        for (uint32_t i = 0; i + 1 < pool_.size(); ++i) pool_[i].next = i + 1;
        pool_.back().next = kNil;
        free_head_ = 0;

        // Only touch the symbols we'll actually use: each side is 1.5 MiB of
        // level array, so allocating all 8 symbols up front would fault in
        // 25 MiB we never read.
        for (uint16_t i = 0; i < num_symbols_; ++i)
            for (auto& d : sides_[i])
                d.levels.assign(PriceBitmap::kBits, Level{0, 0, kNil, kNil});
        for (uint16_t i = 0; i < kMaxSymbols; ++i) {
            cbid_[i] = -1;
            cask_[i] = -1;
            epoch_[i] = 0;
        }
    }

    // ---- feed handlers -----------------------------------------------------

    void on_add(uint16_t sym, uint64_t id, uint8_t side, uint32_t px,
                uint32_t qty, uint32_t account = 0) noexcept {
        if (sym >= num_symbols_ || px >= PriceBitmap::kBits || qty == 0) return;
        if (free_head_ == kNil) { ++dropped_; return; }

        const uint32_t slot = free_head_;
        free_head_ = pool_[slot].next;

        Order& o = pool_[slot];
        o.id = id; o.price = px; o.qty = qty; o.symbol = sym;
        o.side = side; o.live = 1; o.next = kNil; o.prev = kNil;
        o.account = account;
        if (!acct_.empty()) acct_[slot] = account;

        Depth& d = depth(sym, side);
        Level& L = d.levels[px];
        if (L.head == kNil) {
            L.head = L.tail = slot;
            d.bitmap.set(px);
            ++d.levels_live;
        } else {
            pool_[L.tail].next = slot;
            o.prev = L.tail;
            L.tail = slot;
        }
        L.qty += qty;
        ++L.count;
        index_.insert(id, slot);
        ++live_orders_;

        // Cached top of book. An add can only improve the touch price, so a
        // single compare decides it -- no bitmap lookup needed.
        // Cast first. cbid_ starts at -1, and comparing that against an
        // unsigned price promotes it to 4294967295, so an unsigned compare
        // would leave the cache permanently uninitialized.
        const int32_t ipx = static_cast<int32_t>(px);
        if (side == 'B') {
            if (ipx > cbid_[sym]) { cbid_[sym] = ipx; ++epoch_[sym]; }
            else if (ipx == cbid_[sym]) ++epoch_[sym];
        } else {
            if (cask_[sym] < 0 || ipx < cask_[sym]) { cask_[sym] = ipx; ++epoch_[sym]; }
            else if (ipx == cask_[sym]) ++epoch_[sym];
        }
    }

    // Partial cancel or execution. Reducing to zero removes the order.
    void on_reduce(uint64_t id, uint32_t qty) noexcept {
        const uint32_t slot = index_.find(id);
        if (slot == OrderIndex::kNil) { ++unmatched_; return; }
        Order& o = pool_[slot];
        if (qty >= o.qty) { remove_slot(slot); return; }
        o.qty -= qty;
        depth(o.symbol, o.side).levels[o.price].qty -= qty;
        // Size at the touch changed; deeper levels are invisible to a
        // top-of-book consumer, so they don't dirty the epoch.
        const int32_t px = static_cast<int32_t>(o.price);
        if (px == (o.side == 'B' ? cbid_[o.symbol] : cask_[o.symbol]))
            ++epoch_[o.symbol];
    }

    void on_delete(uint64_t id) noexcept {
        const uint32_t slot = index_.find(id);
        if (slot == OrderIndex::kNil) { ++unmatched_; return; }
        remove_slot(slot);
    }

    // A replace forfeits time priority — it goes to the back of the new level.
    void on_replace(uint64_t old_id, uint64_t new_id, uint32_t px,
                    uint32_t qty) noexcept {
        const uint32_t slot = index_.find(old_id);
        if (slot == OrderIndex::kNil) { ++unmatched_; return; }
        const uint16_t sym  = pool_[slot].symbol;
        const uint8_t  side = pool_[slot].side;
        remove_slot(slot);
        on_add(sym, new_id, side, px, qty);
    }

    void apply(const Event& e) noexcept {
        switch (static_cast<MsgType>(e.type)) {
            case MsgType::Add:
                on_add(e.symbol, e.id_a, e.side, e.price, e.qty); break;
            case MsgType::Cancel:
            case MsgType::Execute:
                on_reduce(e.id_a, e.qty); break;
            case MsgType::Delete:
                on_delete(e.id_a); break;
            case MsgType::Replace:
                on_replace(e.id_a, e.id_b, e.price, e.qty); break;
            default: break;
        }
        ++applied_;
    }

    // Clean session restart. A replayed feed re-uses order ids that are still
    // live, which would overwrite index entries and orphan their pool slots --
    // a permanent leak that shows up as live_orders pegged at the pool maximum
    // and stale references climbing without bound. Rather than pretend a replay
    // is a continuation, treat it as what it is: a new session.
    void reset() {
        for (uint32_t i = 0; i + 1 < pool_.size(); ++i) pool_[i].next = i + 1;
        pool_.back().next = kNil;
        free_head_ = 0;
        index_.clear();
        for (uint16_t i = 0; i < num_symbols_; ++i) {
            for (auto& d : sides_[i]) {
                d.bitmap.reset();
                std::fill(d.levels.begin(), d.levels.end(),
                          Level{0, 0, kNil, kNil});
                d.levels_live = 0;
            }
            cbid_[i] = -1;
            cask_[i] = -1;
            ++epoch_[i];   // force a republish: the book just changed radically
        }
        if (!tags_.empty()) std::fill(tags_.begin(), tags_.end(), 0u);
        live_orders_ = 0;
        unmatched_   = 0;
        dropped_     = 0;
    }

    // ---- reads -------------------------------------------------------------

    // O(1) with no memory traffic: the answer is already in a register-sized
    // member, maintained incrementally by the mutators above.
    int32_t best_bid(uint16_t sym) const noexcept { return cbid_[sym]; }
    int32_t best_ask(uint16_t sym) const noexcept { return cask_[sym]; }

    // Authoritative recomputation from the bitmap. Only the tests call these,
    // to assert the cached values never drift from the truth.
    int32_t best_bid_slow(uint16_t sym) const noexcept {
        return sides_[sym][0].bitmap.max();
    }
    int32_t best_ask_slow(uint16_t sym) const noexcept {
        return sides_[sym][1].bitmap.min();
    }

    // ---- primitives the matching layer composes ---------------------------
    // These are book *queries*, not matching logic: the matcher lives in
    // exchange.hpp and reaches the resting queue only through this surface, so
    // the feed-handler path stays exactly as it was.

    struct Resting {
        uint64_t id;
        uint32_t qty;      // remaining, not original
        uint32_t account;  // owner, for self-match prevention
        bool     valid;
    };

    // Oldest resting order at a price level -- the one with time priority.
    // O(1) and hash-free: the level already holds the head slot, so this is a
    // single pool dereference rather than an index lookup.
    Resting front_at(uint16_t sym, uint8_t side, uint32_t px) const noexcept {
        if (sym >= num_symbols_ || px >= PriceBitmap::kBits) return {0, 0, 0, false};
        const uint32_t slot = sides_[sym][side == 'B' ? 0 : 1].levels[px].head;
        if (slot == kNil) return {0, 0, 0, false};
        // One dereference gets id, remaining size and owner together: they
        // share a cache line because account lives inside Order's padding.
        const Order& o = pool_[slot];
        return {o.id, o.qty, o.account, true};
    }

    // ---- per-order annotation (opt-in) ------------------------------------
    // A parallel array the book never interprets. The matching layer stores an
    // account id here for self-match prevention.
    //
    // Deliberately not a field on Order. Order is exactly 32 bytes, two per
    // cache line; a fourth 4-byte field would round it to 40 and cost the
    // feed-handler path packing it gains nothing from, since feed handling has
    // no concept of an account. A side array keeps Order at 32 bytes and is
    // touched only when something actually reads a tag.
    //
    // Off by default: enabling it allocates 4 bytes per pool slot.
    void enable_tags() {
        if (tags_.empty()) tags_.assign(pool_.size(), 0);
    }
    bool tags_enabled() const noexcept { return !tags_.empty(); }

    void set_tag(uint64_t id, uint32_t tag) noexcept {
        if (tags_.empty()) return;
        const uint32_t slot = index_.find(id);
        if (slot != OrderIndex::kNil) tags_[slot] = tag;
    }
    uint32_t tag_at_slot(uint32_t slot) const noexcept {
        return (tags_.empty() || slot >= tags_.size()) ? 0 : tags_[slot];
    }

    // A matching engine must reject a duplicate id before it reaches on_add:
    // inserting a live id twice overwrites its index entry and orphans the
    // original pool slot, which leaks silently rather than failing loudly.
    bool has_order(uint64_t id) const noexcept {
        return index_.find(id) != OrderIndex::kNil;
    }

    struct OrderInfo {
        uint32_t price;
        uint32_t qty;      // remaining
        uint16_t symbol;
        uint8_t  side;
        uint32_t account;
        bool     valid;
    };

    // Everything the book knows about one live order, in a single lookup.
    // Callers that need more than the quantity would otherwise probe the index
    // repeatedly for fields that all live in the same 32-byte Order.
    OrderInfo order_info(uint64_t id) const noexcept {
        const uint32_t slot = index_.find(id);
        if (slot == OrderIndex::kNil) return {0, 0, 0, 0, 0, false};
        const Order& o = pool_[slot];
        return {o.price, o.qty, o.symbol, o.side, o.account, true};
    }

    // Remaining size of a live order, or 0 if it isn't in the book.
    uint32_t order_qty(uint64_t id) const noexcept {
        const uint32_t slot = index_.find(id);
        return slot == OrderIndex::kNil ? 0 : pool_[slot].qty;
    }

    // Walk price levels outward from the touch. The bitmap already knows which
    // levels are occupied, so this skips empty prices in whole 64-bit words
    // rather than stepping tick by tick through a mostly-empty range.
    int32_t next_price_below(uint16_t sym, uint8_t side, uint32_t px) const noexcept {
        if (sym >= num_symbols_) return -1;
        return sides_[sym][side == 'B' ? 0 : 1].bitmap.prev_below(px);
    }
    int32_t next_price_above(uint16_t sym, uint8_t side, uint32_t px) const noexcept {
        if (sym >= num_symbols_) return -1;
        return sides_[sym][side == 'B' ? 0 : 1].bitmap.next_above(px);
    }

    // Bumps only when the touch price or the size at the touch changes. A
    // publisher compares this against its last value and skips everything --
    // including computing top() -- when it hasn't moved.
    uint64_t tob_epoch(uint16_t sym) const noexcept { return epoch_[sym]; }
    uint64_t qty_at(uint16_t sym, uint8_t side, uint32_t px) const noexcept {
        return sides_[sym][side == 'B' ? 0 : 1].levels[px].qty;
    }
    uint32_t orders_at(uint16_t sym, uint8_t side, uint32_t px) const noexcept {
        return sides_[sym][side == 'B' ? 0 : 1].levels[px].count;
    }
    // Order ids at a level, oldest first — proves FIFO priority is intact.
    std::vector<uint64_t> queue_at(uint16_t sym, uint8_t side,
                                   uint32_t px) const {
        std::vector<uint64_t> out;
        for (uint32_t s = sides_[sym][side == 'B' ? 0 : 1].levels[px].head;
             s != kNil; s = pool_[s].next)
            out.push_back(pool_[s].id);
        return out;
    }

    TopOfBook top(uint16_t sym) const noexcept {
        TopOfBook t{};
        t.symbol = sym;
        t.bid_px = best_bid(sym);
        t.ask_px = best_ask(sym);
        t.bid_qty = t.bid_px >= 0 ? sides_[sym][0].levels[t.bid_px].qty : 0;
        t.ask_qty = t.ask_px >= 0 ? sides_[sym][1].levels[t.ask_px].qty : 0;
        return t;
    }

    // Crossed book == a bug in the book, not a market condition.
    bool crossed(uint16_t sym) const noexcept {
        const int32_t b = best_bid(sym), a = best_ask(sym);
        return b >= 0 && a >= 0 && b >= a;
    }

    size_t   capacity()   const noexcept { return pool_.size(); }
    uint64_t applied()    const noexcept { return applied_; }
    uint64_t live_orders()const noexcept { return live_orders_; }
    uint64_t unmatched()  const noexcept { return unmatched_; }
    uint64_t dropped()    const noexcept { return dropped_; }

private:
    struct Depth {
        PriceBitmap       bitmap;
        HugeVector<Level> levels;   // 1.5 MiB/side -> huge pages
        uint32_t          levels_live = 0;
    };

    Depth& depth(uint16_t sym, uint8_t side) noexcept {
        return sides_[sym][side == 'B' ? 0 : 1];
    }

    void remove_slot(uint32_t slot) noexcept {
        Order& o = pool_[slot];
        Depth& d = depth(o.symbol, o.side);
        Level& L = d.levels[o.price];

        if (o.prev != kNil) pool_[o.prev].next = o.next; else L.head = o.next;
        if (o.next != kNil) pool_[o.next].prev = o.prev; else L.tail = o.prev;

        const uint16_t sym  = o.symbol;
        const uint8_t  side = o.side;
        const int32_t  px   = static_cast<int32_t>(o.price);

        L.qty -= o.qty;
        const bool emptied = (--L.count == 0);
        if (emptied) {
            L.head = L.tail = kNil;
            L.qty  = 0;
            d.bitmap.clear(o.price);
            --d.levels_live;
        }

        // Only a removal at the touch can move the top. When the touch level
        // empties we pay one bitmap lookup to find the new one -- rare, because
        // most cancels are deeper in the book.
        if (side == 'B') {
            if (px == cbid_[sym]) {
                if (emptied) cbid_[sym] = d.bitmap.max();
                ++epoch_[sym];
            }
        } else {
            if (px == cask_[sym]) {
                if (emptied) cask_[sym] = d.bitmap.min();
                ++epoch_[sym];
            }
        }

        index_.erase(o.id);
        o.live = 0;
        o.next = free_head_;
        free_head_ = slot;
        --live_orders_;
    }

    static size_t round_up_pow2(size_t v) {
        size_t p = 1;
        while (p < v) p <<= 1;
        return p;
    }

    HugeVector<Order>                             pool_;  // random-access hot
    HugeVector<uint32_t>                          acct_;  // empty unless enabled
    HugeVector<uint32_t>                          tags_;  // empty unless enabled
    OrderIndex                                    index_;
    std::array<std::array<Depth, 2>, kMaxSymbols> sides_;  // [sym][0=bid,1=ask]
    int32_t  cbid_[kMaxSymbols]{};
    int32_t  cask_[kMaxSymbols]{};
    uint64_t epoch_[kMaxSymbols]{};
    uint16_t num_symbols_ = kMaxSymbols;
    uint32_t free_head_   = kNil;
    uint64_t applied_     = 0;
    uint64_t live_orders_ = 0;
    uint64_t unmatched_   = 0;
    uint64_t dropped_     = 0;
};

}  // namespace md
