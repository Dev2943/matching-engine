// gateway.hpp — the boundary between clients and the matching engine.
//
// The engine trusts its input. That is deliberate: it is the innermost, most
// latency-sensitive component, and every check it performs is a check on the
// hot path. The gateway is where untrusted input becomes trusted input.
//
// Three responsibilities the engine cannot have:
//
//   IDENTITY   Clients choose their own order ids, so two clients will
//              eventually both send id 1. The engine has one flat id space and
//              would reject the second as a duplicate -- a spurious reject
//              caused by a stranger. The gateway keys orders on
//              (session, client_order_id) and assigns the exchange id that
//              appears in market data. This is how real venues work, and it is
//              the reason FIX distinguishes ClOrdID from OrderID.
//
//   OWNERSHIP  A cancel must be refused if it targets someone else's order.
//              The engine cannot tell: it sees an id, not a sender.
//
//   TRANSLATION  Clients think in their own order ids. The engine emits
//              exchange ids. Every outbound report is mapped back, and a trade
//              produces TWO reports -- one to the maker, one to the taker --
//              because both sides own a fill.
//
// Single-threaded by design for now. A thread boundary here would split a
// function call; the SPSC ring goes in when a network arrives and there is
// something real to decouple.
#pragma once

#include <cstdint>
#include <unordered_map>
#include <vector>

#include "md/exchange.hpp"
#include "md/market_data.hpp"

namespace md {

using SessionId = uint32_t;
using AccountId = uint32_t;

// ---- inbound: what a client sends ------------------------------------------

struct ClientNewOrder {
    SessionId session       = 0;
    uint64_t  cl_ord_id     = 0;   // unique per session, not globally
    uint64_t  ts            = 0;
    uint32_t  price         = 0;
    uint32_t  qty           = 0;
    uint16_t  symbol        = 0;
    OrderType type          = OrderType::Limit;
    uint8_t   side          = 'B';
};

struct ClientCancel {
    SessionId session        = 0;
    uint64_t  cl_ord_id      = 0;  // id of this cancel request
    uint64_t  orig_cl_ord_id = 0;  // the order being cancelled
    uint64_t  ts             = 0;
};

struct ClientReplace {
    SessionId session        = 0;
    uint64_t  cl_ord_id      = 0;  // id the replacement will carry
    uint64_t  orig_cl_ord_id = 0;
    uint64_t  ts             = 0;
    uint32_t  price          = 0;
    uint32_t  qty            = 0;
};

// ---- outbound: what a client receives ---------------------------------------

enum class ReportType : uint8_t {
    Ack               = 'A',
    Reject            = 'R',
    Fill              = 'F',
    PartialFill       = 'P',
    Rested            = 'L',
    Cancelled         = 'C',
    Expired           = 'X',
    SelfMatchPrevented = 'S',
};

enum class GatewayReject : uint8_t {
    None = 0,
    UnknownSession,
    DuplicateClOrdId,
    UnknownClOrdId,     // cancel/replace naming an order we never saw
    NotOrderOwner,      // the order exists but belongs to another session
    TooManyOpenOrders,
    EngineRejected,     // engine-level validation; see engine_reason
};

struct ExecutionReport {
    uint64_t      seq;                // per-gateway, monotonic
    SessionId     session;
    uint64_t      cl_ord_id;
    uint64_t      exchange_order_id;
    uint64_t      ts;
    uint64_t      exec_id;            // trades only
    uint32_t      price;
    uint32_t      qty;                // filled / rested / cancelled, by type
    uint32_t      leaves_qty;         // still working after this report
    uint16_t      symbol;
    ReportType    type;
    uint8_t       side;
    GatewayReject reject;
    RejectReason  engine_reason;      // meaningful when reject == EngineRejected
    uint8_t       _pad[2];
};

// How long the gateway remembers an order after it stops working.
//
// This is a real trade-off with observable consequences, not an implementation
// detail, so it is a choice rather than a default baked into the code.
//
// The gateway must remember (session, cl_ord_id) -> exchange id to translate
// engine output back to the client. It must ALSO remember it to reject a
// duplicate client order id. Those two needs have different lifetimes: the
// first ends when the order stops working, the second lasts as long as the
// client might reuse the id -- which on a real venue is the whole session.
enum class Retention : uint8_t {
    // Faithful to FIX and to real venues: a client order id is unique for the
    // life of the session. Memory is proportional to orders-per-session, which
    // is finite but large, and is released when the client disconnects.
    KeepForSession = 0,
    // Bounded memory: forget an order entirely once it is filled, cancelled or
    // rejected. The cost is real -- a client can reuse the id of a completed
    // order and the gateway will accept it, because it no longer remembers the
    // order existed.
    EraseOnTerminal,
    // Split by lifetime. The large map (exchange id -> order state) is pruned
    // on terminal; the small one (client id -> exchange id) is kept so
    // duplicate detection stays exact. Bounded where it matters, correct where
    // it counts.
    SplitKeepClientIds,
};

// ---- the gateway ------------------------------------------------------------

class OrderGateway {
public:
    struct Config {
        size_t    max_orders_per_book  = 1u << 20;
        uint16_t  num_symbols          = 1;
        SmpPolicy smp                  = SmpPolicy::CancelNewest;
        uint32_t  max_open_per_session = 100'000;
        Retention retention            = Retention::KeepForSession;
        // Pre-size the id maps. Growing a hash table rehashes every element,
        // which is an unbounded allocation on the order-entry path.
        size_t    reserve_orders       = 0;
        Config() {}   // NSDMIs alone don't make this an aggregate under C++20
    };

    explicit OrderGateway(Config cfg = Config{})
        : cfg_(cfg),
          engine_(cfg.max_orders_per_book, cfg.num_symbols, cfg.smp) {
        reports_.reserve(4096);
        if (cfg.reserve_orders) {
            by_client_id_.reserve(cfg.reserve_orders);
            by_exchange_id_.reserve(cfg.reserve_orders);
        }
    }

    // A session must exist before it can trade. Returns false if already open.
    bool open_session(SessionId s, AccountId account) {
        if (s == 0) return false;              // 0 is reserved for "no session"
        return sessions_.emplace(s, Session{account, 0, 0}).second;
    }

    // Cancels everything the session has working, then forgets it.
    void close_session(SessionId s) {
        auto it = sessions_.find(s);
        if (it == sessions_.end()) return;
        std::vector<uint64_t> owned;
        for (const auto& [exch_id, ref] : by_exchange_id_)
            if (ref.session == s) owned.push_back(exch_id);
        for (uint64_t id : owned) cancel_exchange_order(id, 0);

        // Disconnecting releases everything: whatever the retention policy,
        // an id belonging to a session nobody is on can never need translating
        // or de-duplicating again.
        for (uint64_t id : owned) {
            const auto r = by_exchange_id_.find(id);
            if (r != by_exchange_id_.end()) {
                by_client_id_.erase(ClientKey{s, r->second.cl_ord_id});
                by_exchange_id_.erase(r);
            }
        }
        for (auto i = by_exchange_id_.begin(); i != by_exchange_id_.end(); ) {
            if (i->second.session == s) {
                by_client_id_.erase(ClientKey{s, i->second.cl_ord_id});
                i = by_exchange_id_.erase(i);
            } else {
                ++i;
            }
        }
        sessions_.erase(it);
    }

    // ---- client commands ---------------------------------------------------

    void on_new_order(const ClientNewOrder& c) {
        Session* sess = find_session(c.session);
        if (!sess) { reject(c.session, c.cl_ord_id, 0, c.ts,
                            GatewayReject::UnknownSession); return; }
        if (sess->open_orders >= cfg_.max_open_per_session) {
            reject(c.session, c.cl_ord_id, 0, c.ts,
                   GatewayReject::TooManyOpenOrders); return;
        }
        const ClientKey key{c.session, c.cl_ord_id};
        if (by_client_id_.count(key)) {
            reject(c.session, c.cl_ord_id, 0, c.ts,
                   GatewayReject::DuplicateClOrdId); return;
        }

        // Exchange ids are assigned here and never reused, so market data
        // carries an identifier that is unambiguous across all sessions.
        const uint64_t exch_id = ++next_exchange_id_;

        NewOrder o;
        o.order_id = exch_id;
        o.ts       = c.ts;
        o.price    = c.price;
        o.qty      = c.qty;
        o.account  = sess->account;
        o.symbol   = c.symbol;
        o.type     = c.type;
        o.side     = c.side;

        // Register before submitting: the engine emits events synchronously,
        // and translating them needs the mapping to already exist.
        by_client_id_.emplace(key, exch_id);
        by_exchange_id_.emplace(exch_id, OrderRef{c.session, c.cl_ord_id,
                                                  c.qty, false});
        ++sess->orders_sent;

        engine_.submit(o);
        drain_engine(c.ts);
    }

    void on_cancel(const ClientCancel& c) {
        Session* sess = find_session(c.session);
        if (!sess) { reject(c.session, c.cl_ord_id, 0, c.ts,
                            GatewayReject::UnknownSession); return; }

        const auto it = by_client_id_.find(ClientKey{c.session, c.orig_cl_ord_id});
        if (it == by_client_id_.end()) {
            reject(c.session, c.cl_ord_id, 0, c.ts,
                   GatewayReject::UnknownClOrdId); return;
        }
        const uint64_t exch_id = it->second;

        // Ownership: the lookup is already scoped to this session, so reaching
        // here means the order is ours. A cancel naming another session's
        // client order id simply isn't found -- which is also the right answer
        // for privacy: we don't reveal that someone else's order exists.
        const auto ref = by_exchange_id_.find(exch_id);
        if (ref == by_exchange_id_.end() || ref->second.session != c.session) {
            reject(c.session, c.cl_ord_id, exch_id, c.ts,
                   GatewayReject::NotOrderOwner); return;
        }
        if (!engine_.book().has_order(exch_id)) {
            // Already filled or already cancelled. Not an error worth hiding.
            reject(c.session, c.cl_ord_id, exch_id, c.ts,
                   GatewayReject::UnknownClOrdId); return;
        }
        engine_.cancel(exch_id, c.ts);
        drain_engine(c.ts);
    }

    void on_replace(const ClientReplace& c) {
        Session* sess = find_session(c.session);
        if (!sess) { reject(c.session, c.cl_ord_id, 0, c.ts,
                            GatewayReject::UnknownSession); return; }
        const auto it = by_client_id_.find(ClientKey{c.session, c.orig_cl_ord_id});
        if (it == by_client_id_.end()) {
            reject(c.session, c.cl_ord_id, 0, c.ts,
                   GatewayReject::UnknownClOrdId); return;
        }
        if (by_client_id_.count(ClientKey{c.session, c.cl_ord_id})) {
            reject(c.session, c.cl_ord_id, 0, c.ts,
                   GatewayReject::DuplicateClOrdId); return;
        }
        const uint64_t old_exch = it->second;
        if (!engine_.book().has_order(old_exch)) {
            reject(c.session, c.cl_ord_id, old_exch, c.ts,
                   GatewayReject::UnknownClOrdId); return;
        }

        // A replace inherits the original's instrument and side. A client
        // that wants a different symbol or side is placing a new order, not
        // amending an existing one, and letting replace change them would let
        // an order silently become a different order while keeping its id.
        const auto old_ref = by_exchange_id_.find(old_exch);
        if (old_ref == by_exchange_id_.end()) {
            reject(c.session, c.cl_ord_id, old_exch, c.ts,
                   GatewayReject::UnknownClOrdId);
            return;
        }
        const uint16_t symbol = old_ref->second.symbol;
        const uint8_t  side   = old_ref->second.side;

        const uint64_t new_exch = ++next_exchange_id_;
        NewOrder fresh;
        fresh.order_id = new_exch;
        fresh.ts       = c.ts;
        fresh.price    = c.price;
        fresh.qty      = c.qty;
        fresh.account  = sess->account;
        fresh.symbol   = symbol;
        fresh.type     = OrderType::Limit;
        fresh.side     = side;

        by_client_id_.emplace(ClientKey{c.session, c.cl_ord_id}, new_exch);
        by_exchange_id_.emplace(new_exch, OrderRef{c.session, c.cl_ord_id,
                                                   c.qty, false});
        engine_.replace(old_exch, fresh);
        drain_engine(c.ts);
    }

    // ---- outbound ----------------------------------------------------------

    const std::vector<ExecutionReport>& reports() const noexcept { return reports_; }
    void clear_reports() noexcept { reports_.clear(); }

    const MatchingEngine& engine() const noexcept { return engine_; }
    MatchingEngine&       engine()       noexcept { return engine_; }

    uint64_t sequence()      const noexcept { return seq_; }
    uint64_t orders_accepted() const noexcept { return next_exchange_id_; }
    size_t   open_sessions()  const noexcept { return sessions_.size(); }
    // How much the gateway is remembering. Under KeepForSession this grows
    // with every order; under the other policies it tracks working orders.
    size_t   tracked_orders() const noexcept { return by_exchange_id_.size(); }
    size_t   tracked_client_ids() const noexcept { return by_client_id_.size(); }

    // The gateway is the only component that sees engine output, so it is the
    // only place the fan-out can happen: private execution reports to the one
    // client that owns the order, and a public market data feed to every
    // subscriber. Publishing anywhere else is impossible -- drain_engine()
    // clears the engine's buffers, and whoever looks afterwards finds nothing.
    void attach_feed(MarketDataFeed* feed) noexcept { feed_ = feed; }

    // Exchange order id for a client's order, or 0. Test/diagnostic use.
    uint64_t exchange_id_for(SessionId s, uint64_t cl_ord_id) const {
        const auto it = by_client_id_.find(ClientKey{s, cl_ord_id});
        return it == by_client_id_.end() ? 0 : it->second;
    }

private:
    struct Session {
        AccountId account;
        uint64_t  orders_sent;
        uint32_t  open_orders;
    };
    struct OrderRef {
        SessionId session;
        uint64_t  cl_ord_id;
        uint32_t  leaves;     // quantity still working
        bool      resting;
        uint16_t  symbol = 0;
        uint8_t   side = 'B';
    };
    struct ClientKey {
        SessionId session;
        uint64_t  cl_ord_id;
        bool operator==(const ClientKey& o) const noexcept {
            return session == o.session && cl_ord_id == o.cl_ord_id;
        }
    };
    struct ClientKeyHash {
        size_t operator()(const ClientKey& k) const noexcept {
            // splitmix64 over the pair; client order ids are usually sequential
            // and would otherwise cluster.
            uint64_t x = k.cl_ord_id ^ (uint64_t(k.session) << 40);
            x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ull;
            x ^= x >> 27; x *= 0x94d049bb133111ebull;
            return static_cast<size_t>(x ^ (x >> 31));
        }
    };

    Session* find_session(SessionId s) {
        const auto it = sessions_.find(s);
        return it == sessions_.end() ? nullptr : &it->second;
    }

    void cancel_exchange_order(uint64_t exch_id, uint64_t ts) {
        if (engine_.book().has_order(exch_id)) {
            engine_.cancel(exch_id, ts);
            drain_engine(ts);
        }
    }

    void reject(SessionId s, uint64_t cl_ord_id, uint64_t exch_id, uint64_t ts,
                GatewayReject why, RejectReason engine_why = RejectReason::None) {
        reports_.push_back(ExecutionReport{
            ++seq_, s, cl_ord_id, exch_id, ts, 0, 0, 0, 0, 0,
            ReportType::Reject, 0, why, engine_why, {0, 0},
        });
    }

    void push(ReportType t, const OrderRef& ref, uint64_t exch_id, uint64_t ts,
              uint32_t price, uint32_t qty, uint64_t exec_id = 0) {
        reports_.push_back(ExecutionReport{
            ++seq_, ref.session, ref.cl_ord_id, exch_id, ts, exec_id,
            price, qty, ref.leaves, ref.symbol, t, ref.side,
            GatewayReject::None, RejectReason::None, {0, 0},
        });
    }

    // Translate everything the engine produced into client-facing reports.
    // A trade generates two: the maker's side and the taker's side.
    void drain_engine(uint64_t ts) {
        // Public feed first, while the engine's buffers still hold everything.
        if (feed_) feed_->publish(engine_);

        for (const auto& ev : engine_.events()) {
            const auto it = by_exchange_id_.find(ev.order_id);
            if (it == by_exchange_id_.end()) continue;   // not ours to report
            OrderRef& ref = it->second;
            ref.symbol = ev.symbol ? ev.symbol : ref.symbol;
            if (ev.side) ref.side = ev.side;

            switch (ev.type) {
                case EventType::Accepted:
                    push(ReportType::Ack, ref, ev.order_id, ts, ev.price, ev.qty);
                    break;
                case EventType::Rejected:
                    // A rejected order never worked, so its mapping is dead on
                    // arrival -- and it was registered before submission, so
                    // without this it would leak.
                    mark_terminal(ev.order_id);
                    reject(ref.session, ref.cl_ord_id, ev.order_id, ts,
                           GatewayReject::EngineRejected, ev.reason);
                    break;
                case EventType::Rested:
                    ref.resting = true;
                    ref.leaves  = ev.qty;
                    if (auto* s = find_session(ref.session)) ++s->open_orders;
                    push(ReportType::Rested, ref, ev.order_id, ts, ev.price, ev.qty);
                    break;
                case EventType::Cancelled:
                    mark_terminal(ev.order_id);
                    if (ref.resting) {
                        ref.resting = false;
                        if (auto* s = find_session(ref.session)) --s->open_orders;
                    }
                    ref.leaves = 0;
                    push(ReportType::Cancelled, ref, ev.order_id, ts, ev.price,
                         ev.qty);
                    break;
                case EventType::Expired:
                    mark_terminal(ev.order_id);
                    ref.leaves = 0;
                    push(ReportType::Expired, ref, ev.order_id, ts, ev.price, ev.qty);
                    break;
                case EventType::SelfMatchPrevented:
                    mark_terminal(ev.order_id);
                    if (ref.resting) {
                        ref.resting = false;
                        if (auto* s = find_session(ref.session)) --s->open_orders;
                    }
                    ref.leaves = 0;
                    push(ReportType::SelfMatchPrevented, ref, ev.order_id, ts,
                         ev.price, ev.qty);
                    break;
                case EventType::Filled:
                case EventType::PartiallyFilled:
                    break;   // reported per-trade below, with the exec id
            }
        }

        for (const auto& t : engine_.trades()) {
            report_side(t.taker_order_id, t, ts, /*aggressor=*/true);
            report_side(t.maker_order_id, t, ts, /*aggressor=*/false);
        }
        engine_.clear_output();

        // Retire after every report for this command has been emitted -- a
        // report needs the mapping it is translating through.
        if (cfg_.retention != Retention::KeepForSession) {
            for (uint64_t id : retire_) {
                const auto it = by_exchange_id_.find(id);
                if (it == by_exchange_id_.end()) continue;
                if (cfg_.retention == Retention::EraseOnTerminal)
                    by_client_id_.erase(ClientKey{it->second.session,
                                                  it->second.cl_ord_id});
                by_exchange_id_.erase(it);
            }
        }
        retire_.clear();
    }

    // An order is terminal once it can no longer work: nothing further will
    // ever be reported about it.
    void mark_terminal(uint64_t exch_id) {
        if (cfg_.retention != Retention::KeepForSession) retire_.push_back(exch_id);
    }

    void report_side(uint64_t exch_id, const Trade& t, uint64_t ts, bool aggressor) {
        const auto it = by_exchange_id_.find(exch_id);
        if (it == by_exchange_id_.end()) return;
        OrderRef& ref = it->second;
        ref.leaves = (t.qty >= ref.leaves) ? 0 : ref.leaves - t.qty;
        if (ref.leaves == 0 && ref.resting) {
            ref.resting = false;
            if (auto* s = find_session(ref.session)) --s->open_orders;
        }
        ref.symbol = t.symbol;
        if (!aggressor) ref.side = (t.aggressor == 'B') ? 'S' : 'B';
        push(ref.leaves == 0 ? ReportType::Fill : ReportType::PartialFill,
             ref, exch_id, ts, t.price, t.qty, t.exec_id);
        if (ref.leaves == 0) mark_terminal(exch_id);
    }

    Config                cfg_;
    MatchingEngine        engine_;
    std::unordered_map<SessionId, Session> sessions_;
    // Hash maps here, not the open-addressed index used inside the book. This
    // is the order-entry path, one lookup per command rather than one per fill,
    // and correctness came first. If benchmarking shows it matters, it becomes
    // a candidate in the optimization phase -- not before.
    std::unordered_map<ClientKey, uint64_t, ClientKeyHash> by_client_id_;
    std::unordered_map<uint64_t, OrderRef> by_exchange_id_;
    std::vector<ExecutionReport> reports_;
    std::vector<uint64_t> retire_;     // terminal this command; pruned after
    MarketDataFeed* feed_ = nullptr;   // optional; not owned
    uint64_t next_exchange_id_ = 0;
    uint64_t seq_ = 0;
};

}  // namespace md
