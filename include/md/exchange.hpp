// exchange.hpp — the venue side of the system.
//
// This project does two distinct things, and keeping them apart is the point:
//
//   FEED HANDLER  (order_book.hpp, bench_main.cpp, stream_main.cpp)
//     Consumes a market data feed from a venue we do not operate. Somebody
//     else's matching engine decided a trade happened; we replay the resulting
//     add/cancel/execute stream and reconstruct their book. Executions are
//     *input*.
//
//   MATCHING ENGINE  (this file)
//     Operates a venue. Client orders arrive, we decide what crosses against
//     what, and we emit the executions and book updates that a feed handler
//     downstream would consume. Executions are *output*.
//
// The matcher composes OrderBook through its public surface rather than
// reaching inside it. Nothing in the feed-handler path changed to accommodate
// matching, so its benchmarks and tests remain valid measurements of the same
// code they always measured.
//
// Single writer by construction: one thread owns the engine, and therefore the
// book. That is not a concession to simplicity. Matching must be deterministic
// and replayable -- the same input sequence must always produce the same trades
// -- and deterministic ownership is what buys that. Parallelism, if it ever
// arrives, belongs across instruments, not inside one book.
#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

#include "md/order_book.hpp"

namespace md {

enum class OrderType : uint8_t {
    Limit  = 'L',  // rests any unfilled remainder
    Market = 'M',  // never rests; unfilled remainder is cancelled
    IOC    = 'I',  // takes what it can at its limit, cancels the rest
};

enum class EventType : uint8_t {
    Accepted            = 'A',  // passed validation, about to be matched
    Rejected            = 'R',
    Filled              = 'F',  // fully filled
    PartiallyFilled     = 'P',
    Rested              = 'L',  // remainder joined the book
    Cancelled           = 'C',  // cancel request honoured
    Expired             = 'X',  // Market/IOC remainder discarded
    SelfMatchPrevented  = 'S',  // quantity removed to avoid trading with self
};

enum class RejectReason : uint8_t {
    None = 0,
    ZeroQuantity,
    UnknownSymbol,
    PriceOutOfRange,
    InvalidOrderId,
    DuplicateOrderId,
    UnknownOrder,       // cancel/replace referencing nothing
};

// What to do when an incoming order would trade against its own account.
//
// There is no universally correct answer -- venues differ, and some let the
// participant choose per order. CancelNewest is the most common default and is
// the least surprising: the aggressor caused the collision, so the aggressor
// yields and the resting liquidity is left untouched for everyone else.
enum class SmpPolicy : uint8_t {
    None = 0,      // no checking; account is recorded but never consulted
    CancelNewest,  // stop matching, discard the aggressor's remainder
    CancelOldest,  // remove the resting order, keep matching past it
    CancelBoth,    // remove the resting order and discard the remainder
};

inline const char* reject_text(RejectReason r) {
    switch (r) {
        case RejectReason::None:             return "none";
        case RejectReason::ZeroQuantity:     return "zero quantity";
        case RejectReason::UnknownSymbol:    return "unknown symbol";
        case RejectReason::PriceOutOfRange:  return "price out of range";
        case RejectReason::InvalidOrderId:   return "invalid order id";
        case RejectReason::DuplicateOrderId: return "duplicate order id";
        case RejectReason::UnknownOrder:     return "unknown order";
    }
    return "unknown";
}

// ---- inbound command --------------------------------------------------------

struct NewOrder {
    uint64_t  order_id = 0;      // exchange order id, assigned by the gateway
    uint64_t  ts       = 0;
    uint32_t  price    = 0;      // ticks; ignored for Market
    uint32_t  qty      = 0;
    uint32_t  account  = 0;      // 0 means anonymous: never self-matches
    uint16_t  symbol   = 0;
    OrderType type     = OrderType::Limit;
    uint8_t   side     = 'B';    // 'B' | 'S'
};

// ---- outbound events --------------------------------------------------------

struct Trade {
    uint64_t seq;             // shared outbound sequence
    uint64_t exec_id;
    uint64_t maker_order_id;  // the resting order that was hit
    uint64_t taker_order_id;  // the aggressor
    uint64_t ts;
    uint32_t price;           // the MAKER's price -- see execution note below
    uint32_t qty;
    uint16_t symbol;
    uint8_t  aggressor;       // side of the taker
    uint8_t  _pad;
};

struct OrderEvent {
    uint64_t     seq;
    uint64_t     order_id;
    uint64_t     ts;
    uint32_t     qty;         // meaning depends on type: filled / rested / cancelled
    uint32_t     price;
    uint16_t     symbol;
    EventType    type;
    uint8_t      side;
    RejectReason reason;      // populated only for Rejected
    uint8_t      _pad[3];
};

class MatchingEngine {
public:
    explicit MatchingEngine(size_t max_orders = 1u << 20,
                            uint16_t num_symbols = 1,
                            SmpPolicy smp = SmpPolicy::None)
        : book_(max_orders, num_symbols), smp_(smp), num_symbols_(num_symbols) {
        // Reserved so a normal order produces no allocation. A single order
        // that sweeps thousands of levels can still grow these; that is a real
        // (rare) allocation on the hot path and is measured rather than hidden.
        trades_.reserve(4096);
        events_.reserve(4096);
    }

    // ---- client commands ---------------------------------------------------

    void submit(const NewOrder& o) {
        const RejectReason r = validate(o);
        if (r != RejectReason::None) {
            emit_event(EventType::Rejected, o.order_id, o.symbol, o.side,
                       o.price, o.qty, o.ts, r);
            return;
        }
        emit_event(EventType::Accepted, o.order_id, o.symbol, o.side,
                   o.price, o.qty, o.ts);

        smp_stopped_ = false;
        const uint32_t remaining = match(o);
        const uint32_t filled    = o.qty - remaining;

        if (filled) {
            emit_event(remaining ? EventType::PartiallyFilled : EventType::Filled,
                       o.order_id, o.symbol, o.side, o.price, filled, o.ts);
        }
        if (remaining == 0) return;

        if (smp_stopped_) {
            // Resting the remainder would leave it crossed against the very
            // order we just refused to trade with, so it is discarded whatever
            // its type.
            emit_event(EventType::SelfMatchPrevented, o.order_id, o.symbol,
                       o.side, o.price, remaining, o.ts);
        } else if (o.type == OrderType::Limit) {
            // A partially filled limit order rests its remainder at its own
            // limit price, joining the BACK of that level's queue: it has no
            // time priority it did not earn.
            book_.on_add(o.symbol, o.order_id, o.side, o.price, remaining,
                         o.account);
            emit_event(EventType::Rested, o.order_id, o.symbol, o.side,
                       o.price, remaining, o.ts);
        } else {
            // Market and IOC never rest.
            emit_event(EventType::Expired, o.order_id, o.symbol, o.side,
                       o.price, remaining, o.ts);
        }
    }

    void cancel(uint64_t order_id, uint64_t ts = 0) {
        if (order_id == 0 || !book_.has_order(order_id)) {
            emit_event(EventType::Rejected, order_id, 0, 0, 0, 0, ts,
                       RejectReason::UnknownOrder);
            return;
        }
        book_.on_delete(order_id);
        emit_event(EventType::Cancelled, order_id, 0, 0, 0, 0, ts);
    }

    // Replace is cancel-then-submit, deliberately. A replaced order forfeits
    // time priority, and the new order is fully marketable -- moving a resting
    // bid up through the offer should trade, not sit crossed. Expressing it as
    // two existing operations means it cannot diverge from their semantics.
    void replace(uint64_t old_id, const NewOrder& fresh) {
        if (old_id == 0 || !book_.has_order(old_id)) {
            emit_event(EventType::Rejected, old_id, fresh.symbol, fresh.side,
                       fresh.price, fresh.qty, fresh.ts,
                       RejectReason::UnknownOrder);
            return;
        }
        book_.on_delete(old_id);
        emit_event(EventType::Cancelled, old_id, fresh.symbol, fresh.side,
                   0, 0, fresh.ts);
        submit(fresh);
    }

    // ---- outbound ----------------------------------------------------------

    const std::vector<Trade>&      trades() const noexcept { return trades_; }
    const std::vector<OrderEvent>& events() const noexcept { return events_; }

    // Caller drains after each command (or each batch) and clears.
    void clear_output() noexcept { trades_.clear(); events_.clear(); }

    const OrderBook& book() const noexcept { return book_; }
    OrderBook&       book()       noexcept { return book_; }

    uint64_t  sequence()   const noexcept { return seq_; }
    uint64_t  exec_count() const noexcept { return exec_id_; }
    uint64_t  trade_qty()  const noexcept { return traded_qty_; }
    uint64_t  smp_events() const noexcept { return smp_count_; }
    SmpPolicy smp_policy() const noexcept { return smp_; }
    // Bumped only if the bitmap claims a price level the queue cannot supply,
    // which would be a book bug. Should be zero forever.
    uint64_t book_anomalies() const noexcept { return anomalies_; }

private:
    RejectReason validate(const NewOrder& o) const {
        if (o.order_id == 0)             return RejectReason::InvalidOrderId;
        if (o.qty == 0)                  return RejectReason::ZeroQuantity;
        if (o.symbol >= num_symbols_)    return RejectReason::UnknownSymbol;
        if (o.type != OrderType::Market &&
            o.price >= PriceBitmap::kBits) return RejectReason::PriceOutOfRange;
        if (o.side != 'B' && o.side != 'S') return RejectReason::InvalidOrderId;
        if (book_.has_order(o.order_id)) return RejectReason::DuplicateOrderId;
        return RejectReason::None;
    }

    // Is `resting_px` a price this order is willing to trade at?
    static bool marketable(OrderType t, uint8_t side, uint32_t limit_px,
                           uint32_t resting_px) {
        if (t == OrderType::Market) return true;
        return side == 'B' ? resting_px <= limit_px : resting_px >= limit_px;
    }

    // Cross against resting liquidity, best price first, FIFO within a level.
    // Returns unfilled quantity.
    uint32_t match(const NewOrder& o) {
        uint32_t remaining = o.qty;
        const uint8_t opp = (o.side == 'B') ? 'S' : 'B';

        while (remaining > 0) {
            // Best opposing price. The book maintains this incrementally, so
            // re-reading it each iteration is a register read, not a search --
            // and it is what makes the level walk fall out for free: emptying
            // a level clears its bitmap bit, so the next read is the next
            // level down the book.
            const int32_t best = (o.side == 'B') ? book_.best_ask(o.symbol)
                                                 : book_.best_bid(o.symbol);
            if (best < 0) break;                       // no liquidity left
            if (!marketable(o.type, o.side, o.price, static_cast<uint32_t>(best)))
                break;                                 // book is away from our limit

            const auto resting = book_.front_at(o.symbol, opp,
                                                static_cast<uint32_t>(best));
            if (!resting.valid) { ++anomalies_; break; }

            // ---- self-match prevention -----------------------------------
            // Account 0 is anonymous and never self-matches, which keeps the
            // benchmark and feed-handler paths unaffected.
            if (smp_ != SmpPolicy::None && o.account != 0 &&
                resting.account == o.account) {
                ++smp_count_;
                const bool drop_resting = (smp_ == SmpPolicy::CancelOldest ||
                                           smp_ == SmpPolicy::CancelBoth);
                const bool stop_taker   = (smp_ == SmpPolicy::CancelNewest ||
                                           smp_ == SmpPolicy::CancelBoth);
                if (drop_resting) {
                    emit_event(EventType::SelfMatchPrevented, resting.id,
                               o.symbol, opp, static_cast<uint32_t>(best),
                               resting.qty, o.ts);
                    book_.on_delete(resting.id);
                }
                if (stop_taker) { smp_stopped_ = true; break; }
                // CancelOldest continues: the resting order is gone, so the
                // next iteration sees whatever was behind it. Progress is
                // guaranteed because the queue strictly shrank.
                continue;
            }

            const uint32_t fill = std::min(remaining, resting.qty);
            // fill > 0 always: resting.qty is remaining size and zero-quantity
            // orders are removed by the book, so the loop always progresses.

            emit_trade(o, resting.id, static_cast<uint32_t>(best), fill);

            // Execution happens at the MAKER's price, not the taker's. A buy
            // limit at 105 hitting a resting offer at 103 trades at 103; the
            // aggressor receives the price improvement. This is why price and
            // priority are separate concepts.
            book_.on_reduce(resting.id, fill);
            remaining -= fill;
        }
        return remaining;
    }

    void emit_trade(const NewOrder& taker, uint64_t maker_id, uint32_t px,
                    uint32_t qty) {
        trades_.push_back(Trade{
            ++seq_, ++exec_id_, maker_id, taker.order_id, taker.ts,
            px, qty, taker.symbol, taker.side, 0,
        });
        traded_qty_ += qty;
    }

    void emit_event(EventType t, uint64_t id, uint16_t sym, uint8_t side,
                    uint32_t px, uint32_t qty, uint64_t ts,
                    RejectReason reason = RejectReason::None) {
        events_.push_back(OrderEvent{
            ++seq_, id, ts, qty, px, sym, t, side, reason, {0, 0, 0},
        });
    }

    OrderBook               book_;
    std::vector<Trade>      trades_;
    std::vector<OrderEvent> events_;
    // One monotonic sequence across every outbound event, trades and order
    // events alike. A consumer detects a gap with a single comparison rather
    // than tracking a counter per message type.
    uint64_t  seq_        = 0;
    uint64_t  exec_id_    = 0;
    uint64_t  traded_qty_ = 0;
    uint64_t  anomalies_  = 0;
    uint64_t  smp_count_  = 0;
    bool      smp_stopped_ = false;
    SmpPolicy smp_;
    uint16_t  num_symbols_;
};

}  // namespace md
