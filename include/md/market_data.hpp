// market_data.hpp — the public feed the venue publishes.
//
// Order-by-order, not aggregated depth. Every resting order gets an identifier
// and its own add / execute / delete messages, so a consumer reconstructs the
// book exactly -- including queue position, which aggregated depth throws away.
// This is the shape NASDAQ ITCH uses, and it is why an aggregated "10 levels
// each side" feed is a derived product rather than the primary one: you can
// build depth from order-by-order, but not the reverse.
//
// It also closes the loop in this project. These messages use the same
// vocabulary the feed handler in order_book.hpp already consumes, so the venue
// we operate emits a feed the handler we wrote can rebuild. The strongest test
// available is exactly that: replay into a second book and assert it is
// identical to the first, order for order.
//
// THREE SEQUENCES, three owners. They are deliberately not shared:
//   engine seq   internal ordering of everything the matcher produced
//   gateway seq  the private order-entry stream, per client session
//   market seq   this feed, public, identical for every subscriber
// A client's rejects and acks are nobody else's business, so they must not
// consume numbers in a public sequence -- a subscriber would see gaps that
// were never losses.
//
// This is a simulation of exchange feed mechanics, not an implementation of
// ITCH. The message set is deliberately smaller and the framing is our own.
#pragma once

#include <cstdint>
#include <vector>

#include "md/exchange.hpp"
#include "md/order_book.hpp"

namespace md {

enum class MdType : uint8_t {
    SnapshotStart = '{',  // book state follows, as of `seq`
    SnapshotOrder = 'o',  // one resting order, in queue order
    SnapshotEnd   = '}',
    AddOrder      = 'A',  // an order joined the book
    Execute       = 'E',  // an order traded: prints AND reduces it
    Delete        = 'D',  // an order left the book without trading
    Clear         = 'C',  // book reset; discard local state
};

struct MdMessage {
    uint64_t seq;         // monotonic across the whole feed, gapless
    uint64_t ts;
    uint64_t order_id;    // the resting order this concerns
    uint64_t exec_id;     // Execute only
    uint32_t price;
    uint32_t qty;
    uint16_t symbol;
    MdType   type;
    uint8_t  side;        // 'B' | 'S'
    uint8_t  aggressor;   // Execute only: side of the order that took liquidity
    uint8_t  _pad[3];
};

// ---- publisher --------------------------------------------------------------

class MarketDataFeed {
public:
    MarketDataFeed() { out_.reserve(4096); }

    // Translate everything an engine produced into public messages.
    //
    // Engine events and trades arrive in two vectors but share one engine
    // sequence, so they can be merged back into the exact order the matcher
    // produced them. That ordering is not cosmetic: a partially filled limit
    // order's executes must precede the add of its remainder, or a consumer
    // would briefly see liquidity that had already traded.
    void publish(const MatchingEngine& e) {
        const auto& evs = e.events();
        const auto& trs = e.trades();
        size_t i = 0, j = 0;
        while (i < evs.size() || j < trs.size()) {
            const bool take_event =
                (j == trs.size()) ||
                (i < evs.size() && evs[i].seq < trs[j].seq);
            if (take_event) translate_event(evs[i++]);
            else            translate_trade(trs[j++]);
        }
    }

    // Full book state as of the current sequence. O(resting orders): this is a
    // recovery mechanism, not something to call per update. A consumer asks for
    // one after detecting a gap it cannot repair.
    void snapshot(const OrderBook& book, uint16_t symbol, uint64_t ts = 0) {
        emit(MdType::SnapshotStart, 0, symbol, 0, 0, 0, ts);
        for (const uint8_t side : {'B', 'S'}) {
            // Walk levels from the touch outward so a consumer applying the
            // snapshot sees the book build in the order a trader thinks about
            // it. Within a level, queue order is preserved.
            int32_t px = (side == 'B') ? book.best_bid(symbol)
                                       : book.best_ask(symbol);
            while (px >= 0) {
                for (uint64_t id : book.queue_at(symbol, side,
                                                 static_cast<uint32_t>(px))) {
                    emit(MdType::SnapshotOrder, id, symbol, side,
                         static_cast<uint32_t>(px), book.order_qty(id), ts);
                }
                px = (side == 'B')
                   ? book.next_price_below(symbol, side, static_cast<uint32_t>(px))
                   : book.next_price_above(symbol, side, static_cast<uint32_t>(px));
            }
        }
        emit(MdType::SnapshotEnd, 0, symbol, 0, 0, 0, ts);
    }

    void clear_book(uint16_t symbol, uint64_t ts = 0) {
        emit(MdType::Clear, 0, symbol, 0, 0, 0, ts);
    }

    const std::vector<MdMessage>& messages() const noexcept { return out_; }
    void     drain()    noexcept { out_.clear(); }
    uint64_t sequence() const noexcept { return seq_; }

private:
    void translate_event(const OrderEvent& ev) {
        switch (ev.type) {
            case EventType::Rested:
                // Only a resting order is public. An order that filled on
                // arrival never joined the book and is visible solely through
                // its executes.
                emit(MdType::AddOrder, ev.order_id, ev.symbol, ev.side,
                     ev.price, ev.qty, ev.ts);
                break;
            case EventType::Cancelled:
            case EventType::SelfMatchPrevented:
                // Both remove liquidity. A subscriber cannot tell them apart,
                // and should not: why an order left is private to its owner.
                emit(MdType::Delete, ev.order_id, ev.symbol, ev.side,
                     ev.price, ev.qty, ev.ts);
                break;
            default:
                // Accepted / Rejected / Filled / PartiallyFilled / Expired are
                // order-entry concerns, private to one client.
                break;
        }
    }

    void translate_trade(const Trade& t) {
        // One message does two jobs, as ITCH's execute does: it prints the
        // trade and it reduces the resting order by that quantity. A consumer
        // needs no separate reduce message and cannot apply one without the
        // other.
        MdMessage m{};
        m.seq       = ++seq_;
        m.ts        = t.ts;
        m.order_id  = t.maker_order_id;
        m.exec_id   = t.exec_id;
        m.price     = t.price;
        m.qty       = t.qty;
        m.symbol    = t.symbol;
        m.type      = MdType::Execute;
        m.side      = (t.aggressor == 'B') ? 'S' : 'B';   // the maker's side
        m.aggressor = t.aggressor;
        out_.push_back(m);
    }

    void emit(MdType type, uint64_t id, uint16_t sym, uint8_t side,
              uint32_t px, uint32_t qty, uint64_t ts) {
        MdMessage m{};
        m.seq = ++seq_; m.ts = ts; m.order_id = id;
        m.price = px; m.qty = qty; m.symbol = sym; m.type = type; m.side = side;
        out_.push_back(m);
    }

    std::vector<MdMessage> out_;
    uint64_t seq_ = 0;
};

// ---- consumer ---------------------------------------------------------------

// Rebuilds the venue's book from the feed alone, and notices when it can't.
//
// Gap detection is the point. A consumer that silently applies messages after
// losing one drifts from the venue and has no way to discover it -- the book
// simply becomes quietly wrong, which is worse than being obviously broken. So
// a sequence discontinuity puts the replica into a stale state where it refuses
// further increments until a snapshot arrives.
class BookReplicator {
public:
    explicit BookReplicator(size_t max_orders = 1u << 20,
                            uint16_t num_symbols = 1)
        : book_(max_orders, num_symbols) {}

    void apply(const MdMessage& m) {
        // Snapshot boundaries are always honoured: they are how recovery works.
        if (m.type == MdType::SnapshotStart) {
            book_.reset();
            in_snapshot_ = true;
            stale_       = false;
            expected_    = m.seq + 1;
            ++snapshots_;
            return;
        }
        if (m.type == MdType::SnapshotEnd) {
            in_snapshot_ = false;
            expected_    = m.seq + 1;
            return;
        }

        if (m.seq != expected_) {
            // Out of order or missing. Either way we can no longer trust the
            // replica; wait for a snapshot rather than guess.
            ++gaps_;
            missed_ += (m.seq > expected_) ? (m.seq - expected_) : 0;
            stale_ = true;
            return;
        }
        ++expected_;
        if (stale_) return;         // still waiting for recovery

        switch (m.type) {
            case MdType::SnapshotOrder:
            case MdType::AddOrder:
                book_.on_add(m.symbol, m.order_id, m.side, m.price, m.qty);
                break;
            case MdType::Execute:
                // Reduces the maker; the book removes it if this empties it.
                book_.on_reduce(m.order_id, m.qty);
                ++trades_seen_;
                traded_qty_ += m.qty;
                break;
            case MdType::Delete:
                book_.on_delete(m.order_id);
                break;
            case MdType::Clear:
                book_.reset();
                break;
            default:
                break;
        }
        ++applied_;
    }

    void apply_all(const std::vector<MdMessage>& msgs) {
        for (const auto& m : msgs) apply(m);
    }

    const OrderBook& book() const noexcept { return book_; }
    bool     stale()       const noexcept { return stale_; }
    bool     in_snapshot() const noexcept { return in_snapshot_; }
    uint64_t gaps()        const noexcept { return gaps_; }
    uint64_t missed()      const noexcept { return missed_; }
    uint64_t applied()     const noexcept { return applied_; }
    uint64_t snapshots()   const noexcept { return snapshots_; }
    uint64_t trades_seen() const noexcept { return trades_seen_; }
    uint64_t traded_qty()  const noexcept { return traded_qty_; }
    uint64_t expected_seq() const noexcept { return expected_; }

private:
    OrderBook book_;
    uint64_t  expected_    = 1;
    uint64_t  gaps_        = 0;
    uint64_t  missed_      = 0;
    uint64_t  applied_     = 0;
    uint64_t  snapshots_   = 0;
    uint64_t  trades_seen_ = 0;
    uint64_t  traded_qty_  = 0;
    bool      stale_       = false;
    bool      in_snapshot_ = false;
};

// True when two books agree on everything a subscriber could observe.
inline bool books_agree(const OrderBook& a, const OrderBook& b,
                        uint16_t symbol) {
    if (a.best_bid(symbol) != b.best_bid(symbol)) return false;
    if (a.best_ask(symbol) != b.best_ask(symbol)) return false;
    if (a.live_orders() != b.live_orders())       return false;
    for (const uint8_t side : {'B', 'S'}) {
        int32_t px = (side == 'B') ? a.best_bid(symbol) : a.best_ask(symbol);
        while (px >= 0) {
            const uint32_t p = static_cast<uint32_t>(px);
            if (a.qty_at(symbol, side, p) != b.qty_at(symbol, side, p)) return false;
            if (a.orders_at(symbol, side, p) != b.orders_at(symbol, side, p)) return false;
            // Queue order too: same orders in the same priority.
            if (a.queue_at(symbol, side, p) != b.queue_at(symbol, side, p)) return false;
            px = (side == 'B') ? a.next_price_below(symbol, side, p)
                               : a.next_price_above(symbol, side, p);
        }
    }
    return true;
}

}  // namespace md
