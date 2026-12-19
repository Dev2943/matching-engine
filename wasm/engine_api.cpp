// engine_api.cpp — a thin C interface over the unmodified engine headers,
// compiled to WebAssembly so the explainer site runs the real matching engine
// in the visitor's browser.
//
// Nothing here re-implements matching. Every order goes through OrderGateway ->
// MatchingEngine -> OrderBook exactly as in venue_main.cpp, the public feed is
// produced by MarketDataFeed, and a BookReplicator rebuilds the book from that
// feed alone. This file only moves data across the JS boundary as JSON.
//
// Build: wasm/build.sh  (clang --target=wasm32-wasi, reactor model)

#include <chrono>
#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

#include "md/gateway.hpp"
#include "md/market_data.hpp"
#include "md/simulator.hpp"

using namespace md;

#if defined(__wasm__)
#define EXPORT(name) extern "C" __attribute__((export_name(#name)))
#else
#define EXPORT(name) extern "C"   // native build, used by the parity test
#endif

namespace {

constexpr SessionId kYou       = 100;   // the visitor, like kTraderSession
constexpr AccountId kYouAcct   = 9100;
constexpr uint32_t  kMid       = 32768; // ticks; the site shows 1 tick = $0.01
constexpr size_t    kMaxOrders = 1u << 16;
constexpr size_t    kTapeKeep  = 120;
constexpr size_t    kLogKeep   = 400;

// ---- tiny JSON writer ------------------------------------------------------
struct Json {
    std::string s;
    bool first = true;
    void raw(const char* t) { s += t; }
    void comma() { if (!first) s += ','; first = false; }
    void key(const char* k) { comma(); s += '"'; s += k; s += "\":"; first = true; }
    void num(uint64_t v) { comma(); s += std::to_string(v); }
    void inum(int64_t v) { comma(); s += std::to_string(v); }
    void ch(char c) { comma(); s += '"'; s += c; s += '"'; }
    void boolean(bool b) { comma(); s += b ? "true" : "false"; }
    void open(char c) { comma(); s += c; first = true; }
    void close(char c) { s += c; first = false; }
};

struct Fill {           // one execution, joined from the feed and the reports
    uint64_t seq, exec_id, maker_id;
    uint32_t price, qty;
    uint8_t  aggressor;
    uint32_t maker_session, taker_session;
};

struct Venue {
    std::unique_ptr<OrderGateway>    gw;
    std::unique_ptr<MarketDataFeed>  feed;
    std::unique_ptr<BookReplicator>  rep;
    std::unique_ptr<MarketSimulator> sim;
    std::unordered_map<uint64_t, uint32_t> owner;  // exchange id -> session
    std::unordered_map<SessionId, uint64_t> next_cl;
    std::vector<ExecutionReport> log;              // non-simulated sessions
    std::vector<Fill> tape;                        // every execution
    uint64_t md_messages = 0;
    uint64_t commands    = 0;
    uint64_t clock       = 0;
    bool ready = false;
};

Venue venues[2];
std::string out;

Venue* get(int v) { return (v >= 0 && v < 2 && venues[v].ready) ? &venues[v] : nullptr; }

bool is_sim(uint32_t session) { return session >= 1 && session <= 9; }

// Move everything the last command produced out of the gateway and the feed:
// feed messages go to the replica (as a subscriber would receive them), fills
// are joined into a tape, and reports for non-simulated sessions are logged.
void pump(Venue& V) {
    const auto& msgs = V.feed->messages();
    std::vector<Fill> fresh;
    for (const auto& m : msgs) {
        V.rep->apply(m);
        ++V.md_messages;
        if (m.type == MdType::Execute) {
            const auto it = V.owner.find(m.order_id);
            fresh.push_back(Fill{m.seq, m.exec_id, m.order_id, m.price, m.qty,
                                 m.aggressor,
                                 it == V.owner.end() ? 0u : it->second, 0u});
        }
    }
    V.feed->drain();

    for (const auto& r : V.gw->reports()) {
        if (r.type == ReportType::Ack) V.owner[r.exchange_order_id] = r.session;
        if ((r.type == ReportType::Fill || r.type == ReportType::PartialFill) && r.exec_id) {
            for (auto& f : fresh)
                if (f.exec_id == r.exec_id && f.maker_id != r.exchange_order_id)
                    f.taker_session = r.session;
        }
        if (!is_sim(r.session)) V.log.push_back(r);
        // Forget ids that can never trade again, so the map stays small.
        const bool terminal =
            r.type == ReportType::Cancelled || r.type == ReportType::Expired ||
            r.type == ReportType::Reject || r.type == ReportType::SelfMatchPrevented ||
            ((r.type == ReportType::Fill || r.type == ReportType::PartialFill) && r.leaves_qty == 0);
        if (terminal && r.exchange_order_id) {
            // Keep the id until its execution has been joined above.
            bool pending = false;
            for (const auto& f : fresh) if (f.maker_id == r.exchange_order_id) pending = true;
            if (!pending) V.owner.erase(r.exchange_order_id);
        }
    }
    V.gw->clear_reports();
    for (const auto& f : fresh) V.tape.push_back(f);
    if (V.tape.size() > kTapeKeep) V.tape.erase(V.tape.begin(), V.tape.end() - kTapeKeep);
    if (V.log.size() > kLogKeep)   V.log.erase(V.log.begin(), V.log.end() - kLogKeep);
}

uint32_t session_of_account(uint32_t account) {
    if (account == kYouAcct) return kYou;
    if (account > 2000 && account < 3000) return account - 2000;  // tour actors
    if (account > 1000 && account < 2000) return account - 1000;  // simulator
    return 0;
}

// Does the replica, rebuilt only from the public feed, match the venue's book
// exactly: same levels, same size and count, same queue order?
bool replica_identical(const OrderBook& a, const OrderBook& b, uint64_t& levels) {
    levels = 0;
    for (const uint8_t side : {'B', 'S'}) {
        int32_t pa = side == 'B' ? a.best_bid(0) : a.best_ask(0);
        int32_t pb = side == 'B' ? b.best_bid(0) : b.best_ask(0);
        while (pa >= 0 || pb >= 0) {
            if (pa != pb) return false;
            const uint32_t px = static_cast<uint32_t>(pa);
            if (a.qty_at(0, side, px) != b.qty_at(0, side, px)) return false;
            if (a.orders_at(0, side, px) != b.orders_at(0, side, px)) return false;
            if (a.queue_at(0, side, px) != b.queue_at(0, side, px)) return false;
            ++levels;
            pa = side == 'B' ? a.next_price_below(0, side, px) : a.next_price_above(0, side, px);
            pb = side == 'B' ? b.next_price_below(0, side, px) : b.next_price_above(0, side, px);
        }
    }
    return a.live_orders() == b.live_orders();
}

void write_report(Json& j, const ExecutionReport& r) {
    j.open('{');
    j.key("seq");  j.num(r.seq);
    j.key("ses");  j.num(r.session);
    j.key("cl");   j.num(r.cl_ord_id);
    j.key("id");   j.num(r.exchange_order_id);
    j.key("t");    j.ch(static_cast<char>(r.type));
    j.key("side"); j.ch(r.side ? static_cast<char>(r.side) : '-');
    j.key("px");   j.num(r.price);
    j.key("qty");  j.num(r.qty);
    j.key("lv");   j.num(r.leaves_qty);
    j.key("ex");   j.num(r.exec_id);
    j.key("rj");   j.num(static_cast<uint32_t>(r.reject));
    j.key("er");   j.num(static_cast<uint32_t>(r.engine_reason));
    j.close('}');
}

}  // namespace

// ---- lifecycle ---------------------------------------------------------------

// mode 0: live market (simulated participants, primed book)
// mode 1: guided tour (empty book; actors are sessions 11-13)
EXPORT(me_init) void me_init(int v, int mode, uint32_t seed) {
    if (v < 0 || v > 1) return;
    Venue& V = venues[v];
    V = Venue{};
    OrderGateway::Config g;
    g.num_symbols         = 1;
    g.smp                 = SmpPolicy::CancelNewest;   // as in venue_main.cpp
    g.max_orders_per_book = kMaxOrders;
    g.retention           = Retention::SplitKeepClientIds;
    g.reserve_orders      = 1u << 14;
    V.gw   = std::make_unique<OrderGateway>(g);
    V.feed = std::make_unique<MarketDataFeed>();
    V.rep  = std::make_unique<BookReplicator>(kMaxOrders, 1);
    V.gw->attach_feed(V.feed.get());
    V.gw->open_session(kYou, kYouAcct);
    if (mode == 0) {
        SimConfig s;
        s.participants = 6;
        s.mid          = kMid;
        s.max_resting  = 1500;   // keep the demo book readable
        s.depth_ticks  = 30;
        s.seed         = 0xC0FFEE ^ seed;
        V.sim = std::make_unique<MarketSimulator>(*V.gw, s);
        V.sim->prime(12, 3);
    } else {
        for (SessionId s = 11; s <= 13; ++s) V.gw->open_session(s, 2000 + s);
    }
    V.ready = true;
    pump(V);
    V.log.clear();
    V.tape.clear();
}

// ---- commands -----------------------------------------------------------------

// side: 'B' | 'S'; type: 'L' limit, 'M' market, 'I' IOC. Returns the client id.
EXPORT(me_submit) uint32_t me_submit(int v, uint32_t session, uint32_t side,
                                     uint32_t type, uint32_t price, uint32_t qty) {
    Venue* V = get(v);
    if (!V || is_sim(session)) return 0;
    ClientNewOrder o;
    o.session   = session;
    o.cl_ord_id = ++V->next_cl[session];
    o.ts        = ++V->clock;
    o.price     = price;
    o.qty       = qty;
    o.symbol    = 0;
    o.side      = static_cast<uint8_t>(side);
    o.type      = type == 'M' ? OrderType::Market : type == 'I' ? OrderType::IOC
                                                                 : OrderType::Limit;
    V->gw->on_new_order(o);
    ++V->commands;
    pump(*V);
    return static_cast<uint32_t>(o.cl_ord_id);
}

EXPORT(me_cancel) void me_cancel(int v, uint32_t session, uint32_t cl_ord_id) {
    Venue* V = get(v);
    if (!V || is_sim(session)) return;
    ClientCancel c;
    c.session        = session;
    c.cl_ord_id      = ++V->next_cl[session];
    c.orig_cl_ord_id = cl_ord_id;
    c.ts             = ++V->clock;
    V->gw->on_cancel(c);
    ++V->commands;
    pump(*V);
}

// Advance the simulated market by up to n commands.
EXPORT(me_sim) uint32_t me_sim(int v, uint32_t n) {
    Venue* V = get(v);
    if (!V || !V->sim) return 0;
    uint32_t sent = 0;
    // In small batches so the replica and tape see every message in order.
    while (sent < n) {
        const uint32_t k = V->sim->step(std::min<uint32_t>(16, n - sent));
        if (k == 0) break;
        sent += k;
        pump(*V);
    }
    V->commands += sent;
    return sent;
}

// ---- reads (each returns a NUL-terminated JSON string) ------------------------

// Reports for the visitor / tour actors and the execution tape since last call.
EXPORT(me_drain) const char* me_drain(int v) {
    Venue* V = get(v);
    Json j;
    j.open('{');
    j.key("reports"); j.open('[');
    if (V) for (const auto& r : V->log) write_report(j, r);
    j.close(']');
    j.key("tape"); j.open('[');
    if (V) for (const auto& f : V->tape) {
        j.open('{');
        j.key("seq"); j.num(f.seq);
        j.key("ex");  j.num(f.exec_id);
        j.key("mid"); j.num(f.maker_id);
        j.key("px");  j.num(f.price);
        j.key("qty"); j.num(f.qty);
        j.key("ag");  j.ch(static_cast<char>(f.aggressor));
        j.key("ms");  j.num(f.maker_session);
        j.key("ts");  j.num(f.taker_session);
        j.close('}');
    }
    j.close(']');
    j.close('}');
    if (V) { V->log.clear(); V->tape.clear(); }
    out = std::move(j.s);
    return out.c_str();
}

// Depth: `levels` per side from the touch; queue detail for the first `qlevels`.
EXPORT(me_book) const char* me_book(int v, uint32_t levels, uint32_t qlevels) {
    Venue* V = get(v);
    Json j;
    j.open('{');
    if (V) {
        const OrderBook& b = V->gw->engine().book();
        for (const uint8_t side : {'B', 'S'}) {
            j.key(side == 'B' ? "bids" : "asks");
            j.open('[');
            int32_t px = side == 'B' ? b.best_bid(0) : b.best_ask(0);
            for (uint32_t l = 0; px >= 0 && l < levels; ++l) {
                const uint32_t p = static_cast<uint32_t>(px);
                j.open('[');
                j.num(p); j.num(b.qty_at(0, side, p)); j.num(b.orders_at(0, side, p));
                j.open('[');
                if (l < qlevels) {
                    uint32_t shown = 0;
                    for (uint64_t id : b.queue_at(0, side, p)) {
                        if (++shown > 40) break;
                        const auto info = b.order_info(id);
                        j.open('[');
                        j.num(id); j.num(info.qty); j.num(session_of_account(info.account));
                        j.close(']');
                    }
                }
                j.close(']');
                j.close(']');
                px = side == 'B' ? b.next_price_below(0, side, p) : b.next_price_above(0, side, p);
            }
            j.close(']');
        }
    }
    j.close('}');
    out = std::move(j.s);
    return out.c_str();
}

EXPORT(me_stats) const char* me_stats(int v) {
    Venue* V = get(v);
    Json j;
    j.open('{');
    if (V) {
        const auto& e = V->gw->engine();
        const OrderBook& b = e.book();
        uint64_t levels = 0;
        const bool same = replica_identical(b, V->rep->book(), levels);
        j.key("commands");   j.num(V->commands + (V->sim ? 0 : 0));
        j.key("gwSeq");      j.num(V->gw->sequence());
        j.key("accepted");   j.num(V->gw->orders_accepted());
        j.key("engSeq");     j.num(e.sequence());
        j.key("execs");      j.num(e.exec_count());
        j.key("tradedQty");  j.num(e.trade_qty());
        j.key("smp");        j.num(e.smp_events());
        j.key("anomalies");  j.num(e.book_anomalies());
        j.key("mdSeq");      j.num(V->feed->sequence());
        j.key("mdMsgs");     j.num(V->md_messages);
        j.key("repApplied"); j.num(V->rep->applied());
        j.key("repStale");   j.boolean(V->rep->stale());
        j.key("repGaps");    j.num(V->rep->gaps());
        j.key("identical");  j.boolean(same);
        j.key("levels");     j.num(levels);
        j.key("live");       j.num(b.live_orders());
        j.key("repLive");    j.num(V->rep->book().live_orders());
        j.key("bid");        j.inum(b.best_bid(0));
        j.key("ask");        j.inum(b.best_ask(0));
        j.key("crossed");    j.boolean(b.crossed(0));
    }
    j.close('}');
    out = std::move(j.s);
    return out.c_str();
}

// ---- benchmark ------------------------------------------------------------------
// The same mixed stream as src/bench_match.cpp section 4: 80% passive / 12%
// aggressive / 20% cancel, mt19937_64 seeded 0xA11CE, 40 levels, qty 1..100.
// The caller times it; no instrumentation inside the loop.
namespace { std::unique_ptr<MatchingEngine> bench_engine; }

EXPORT(me_bench_prepare) void me_bench_prepare() {
    bench_engine = std::make_unique<MatchingEngine>(1u << 19, 1);
}

EXPORT(me_bench_run) const char* me_bench_run(uint32_t n) {
    if (!bench_engine) me_bench_prepare();
    MatchingEngine& e = *bench_engine;
    std::mt19937_64 rng(0xA11CE);
    auto uni = [&](uint32_t m) { return static_cast<uint32_t>(rng() % m); };
    std::vector<uint64_t> live;
    live.reserve(1u << 18);
    uint64_t id = 1;
    for (size_t i = 0; i < n; ++i) {
        const int roll = static_cast<int>(uni(100));
        if (roll < 20 && !live.empty()) {
            const size_t k = uni(static_cast<uint32_t>(live.size()));
            e.cancel(live[k]);
            live[k] = live.back();
            live.pop_back();
        } else {
            const bool buy = rng() & 1;
            const bool aggressive = roll >= 88;
            const uint32_t px = aggressive
                ? (buy ? kMid + 2 : kMid - 2)
                : (buy ? kMid - 1 - uni(40) : kMid + 1 + uni(40));
            NewOrder o{id, 0, px, 1 + uni(100), 0, 0, OrderType::Limit,
                       static_cast<uint8_t>(buy ? 'B' : 'S')};
            e.submit(o);
            if (e.book().has_order(id)) live.push_back(id);
            ++id;
        }
        e.clear_output();
    }
    Json j;
    j.open('{');
    j.key("orders");    j.num(n);
    j.key("execs");     j.num(e.exec_count());
    j.key("tradedQty"); j.num(e.trade_qty());
    j.key("resting");   j.num(e.book().live_orders());
    j.key("bid");       j.inum(e.book().best_bid(0));
    j.key("ask");       j.inum(e.book().best_ask(0));
    j.key("crossed");   j.boolean(e.book().crossed(0));
    j.key("anomalies"); j.num(e.book_anomalies());
    j.close('}');
    bench_engine.reset();
    out = std::move(j.s);
    return out.c_str();
}

EXPORT(me_sizeof_order) uint32_t me_sizeof_order() { return sizeof(Order); }
EXPORT(me_bitmap_bits) uint32_t me_bitmap_bits() { return PriceBitmap::kBits; }
