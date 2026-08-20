// naive_book.hpp — the textbook implementation, kept honest as a control.
//
// This is what almost every "I built an order book" repo contains, and it is
// not a straw man: it uses the right asymptotics (std::map for ordered prices,
// a hash map for id lookup, and a stored list iterator so unlinking is O(1)).
// On paper it matches the optimized book operation for operation.
//
// It loses anyway, because latency is not asymptotics. Every std::map insert
// allocates a red-black node; every best-price read is a pointer chase through
// nodes scattered across the heap; every erase frees. The optimized book has
// identical complexity and a completely different cache and allocator profile.
//
// Keeping this around is the point: "it's faster" is an assertion, "it's 4x
// faster at p99 on the same feed, and here's the harness" is an engineering
// result.
#pragma once

#include <cstdint>
#include <list>
#include <map>
#include <iterator>
#include <unordered_map>

#include "md/protocol.hpp"

namespace md {

class NaiveOrderBook {
public:
    explicit NaiveOrderBook(size_t reserve_hint = 1u << 20) {
        orders_.reserve(reserve_hint);
    }

    void on_add(uint16_t sym, uint64_t id, uint8_t side, uint32_t px,
                uint32_t qty) {
        if (sym >= kMaxSymbols || qty == 0) return;
        auto& lv = side_map(sym, side)[px];
        lv.first += qty;
        lv.second.push_back(id);
        auto it = std::prev(lv.second.end());
        orders_.emplace(id, Ref{it, px, qty, sym, side});
    }

    void on_reduce(uint64_t id, uint32_t qty) {
        auto it = orders_.find(id);
        if (it == orders_.end()) { ++unmatched_; return; }
        if (qty >= it->second.qty) { erase(it); return; }
        it->second.qty -= qty;
        side_map(it->second.sym, it->second.side)[it->second.px].first -= qty;
    }

    void on_delete(uint64_t id) {
        auto it = orders_.find(id);
        if (it == orders_.end()) { ++unmatched_; return; }
        erase(it);
    }

    void on_replace(uint64_t old_id, uint64_t new_id, uint32_t px,
                    uint32_t qty) {
        auto it = orders_.find(old_id);
        if (it == orders_.end()) { ++unmatched_; return; }
        const uint16_t sym = it->second.sym;
        const uint8_t side = it->second.side;
        erase(it);
        on_add(sym, new_id, side, px, qty);
    }

    void apply(const Event& e) {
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

    int32_t best_bid(uint16_t sym) const {
        const auto& m = bids_[sym];
        return m.empty() ? -1 : (int32_t)m.rbegin()->first;
    }
    int32_t best_ask(uint16_t sym) const {
        const auto& m = asks_[sym];
        return m.empty() ? -1 : (int32_t)m.begin()->first;
    }
    uint64_t qty_at(uint16_t sym, uint8_t side, uint32_t px) const {
        const auto& m = (side == 'B') ? bids_[sym] : asks_[sym];
        auto it = m.find(px);
        return it == m.end() ? 0 : it->second.first;
    }
    uint64_t applied()   const { return applied_; }
    uint64_t unmatched() const { return unmatched_; }
    size_t   live()      const { return orders_.size(); }

private:
    using Fifo  = std::list<uint64_t>;
    using LevelT = std::pair<uint64_t, Fifo>;  // aggregate qty, time-priority
    using SideT = std::map<uint32_t, LevelT>;

    struct Ref {
        Fifo::iterator it;
        uint32_t px;
        uint32_t qty;
        uint16_t sym;
        uint8_t  side;
    };

    SideT& side_map(uint16_t sym, uint8_t side) {
        return side == 'B' ? bids_[sym] : asks_[sym];
    }

    void erase(std::unordered_map<uint64_t, Ref>::iterator it) {
        auto& m  = side_map(it->second.sym, it->second.side);
        auto  lit = m.find(it->second.px);
        if (lit != m.end()) {
            lit->second.first -= it->second.qty;
            lit->second.second.erase(it->second.it);
            if (lit->second.second.empty()) m.erase(lit);  // node free
        }
        orders_.erase(it);
    }

    std::unordered_map<uint64_t, Ref> orders_;
    mutable SideT bids_[kMaxSymbols];
    mutable SideT asks_[kMaxSymbols];
    uint64_t applied_   = 0;
    uint64_t unmatched_ = 0;
};

}  // namespace md
