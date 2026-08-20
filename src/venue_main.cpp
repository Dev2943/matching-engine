// venue_main.cpp — the exchange as a running process.
//
//   stdin   commands, one per line, from the trading terminal
//   stdout  state frames, one JSON object per line, ~20 per second
//
// Everything that touches the book runs on one thread. Commands arriving from
// stdin cross an SPSC ring to reach it, exactly as the Phase 11 design
// intended: the reader thread blocks on I/O, the engine thread never does.
// Deterministic ownership of the book is what makes matching replayable, and
// no amount of parallelism is worth giving that up at these volumes.
//
// The human trader is session 100, holding an account distinct from every
// simulated participant. Their orders queue against simulated liquidity under
// the same price-time priority -- there is no special case for them anywhere
// in the engine, which is the point. If your bid sits behind a simulated bid
// at the same price, it fills second.
//
// Latency figures reported here are gateway-command latency measured in this
// process. They are NOT the matching engine's latency: that is bench_match,
// which excludes gateway translation, and they are NOT end-to-end application
// latency, which would include the browser. Reporting one as another is the
// single easiest way to make a trading system look faster than it is.

#include <atomic>
#include <cctype>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "md/gateway.hpp"
#include "md/live_stats.hpp"
#include "md/market_data.hpp"
#include "md/simulator.hpp"
#include "md/spsc_ring.hpp"
#include "md/tsc.hpp"

using namespace md;

namespace {

constexpr SessionId kTraderSession = 100;
constexpr AccountId kTraderAccount = 9000;
constexpr size_t    kCmdRing       = 1u << 12;
constexpr size_t    kDepthLevels   = 10;
constexpr size_t    kTapeSize      = 40;

// ---- commands from the terminal --------------------------------------------
// A compact keyword protocol rather than JSON: the engine thread should not be
// parsing a general grammar, and every field here is a number or a single
// character. The bridge translates browser JSON into these lines.
//
//   NEW side=B px=32768 qty=100 type=L
//   CANCEL cl=17
//   CANCELALL
//   SIM run=1 rate=5000
//   RESET
enum class CmdKind : uint8_t { None, New, Cancel, CancelAll, Sim, Reset };

struct Command {
    CmdKind   kind = CmdKind::None;
    uint64_t  cl   = 0;
    uint32_t  px   = 0;
    uint32_t  qty  = 0;
    // Presence is tracked explicitly. Rate 0 is a legal value meaning
    // "unthrottled", so `if (rate)` would silently discard the MAX command --
    // the same zero-is-both-absent-and-meaningful confusion that made rate 0
    // freeze the simulator one layer down.
    bool      has_rate = false;
    uint32_t  rate = 0;
    uint8_t   side = 'B';
    OrderType type = OrderType::Limit;
    int8_t    run  = -1;      // -1 = unchanged
};

// Read `key=value` out of a line without allocating.
bool field(const char* line, const char* key, uint64_t& out) {
    const size_t klen = std::strlen(key);
    for (const char* p = line; *p; ++p) {
        if (std::strncmp(p, key, klen) == 0 && p[klen] == '=') {
            out = std::strtoull(p + klen + 1, nullptr, 10);
            return true;
        }
    }
    return false;
}
bool field_char(const char* line, const char* key, char& out) {
    const size_t klen = std::strlen(key);
    for (const char* p = line; *p; ++p) {
        if (std::strncmp(p, key, klen) == 0 && p[klen] == '=') {
            out = p[klen + 1];
            return true;
        }
    }
    return false;
}

Command parse_command(const char* line) {
    Command c;
    uint64_t v = 0;
    char ch = 0;
    if      (!std::strncmp(line, "NEW", 3))       c.kind = CmdKind::New;
    else if (!std::strncmp(line, "CANCELALL", 9)) c.kind = CmdKind::CancelAll;
    else if (!std::strncmp(line, "CANCEL", 6))    c.kind = CmdKind::Cancel;
    else if (!std::strncmp(line, "SIM", 3))       c.kind = CmdKind::Sim;
    else if (!std::strncmp(line, "RESET", 5))     c.kind = CmdKind::Reset;
    else return c;

    if (field(line, "px", v))   c.px  = (uint32_t)v;
    if (field(line, "qty", v))  c.qty = (uint32_t)v;
    if (field(line, "cl", v))   c.cl  = v;
    if (field(line, "rate", v)) { c.rate = (uint32_t)v; c.has_rate = true; }
    if (field(line, "run", v))  c.run = (int8_t)v;
    if (field_char(line, "side", ch)) c.side = (uint8_t)ch;
    if (field_char(line, "type", ch)) {
        c.type = (ch == 'M') ? OrderType::Market
               : (ch == 'I') ? OrderType::IOC : OrderType::Limit;
    }
    return c;
}

// ---- what the terminal displays --------------------------------------------

struct DepthLevel { uint32_t px, qty, orders; };

struct TapeEntry {
    uint64_t exec_id;
    uint32_t px, qty;
    uint8_t  aggressor;
    uint64_t ts_ns;
};

struct WorkingOrder {
    uint64_t cl, exch;
    uint32_t px, orig_qty, leaves;
    uint8_t  side;
    char     status[16];
};

struct ExecEntry {
    uint64_t cl, exec_id;
    uint32_t px, qty;
    uint8_t  side;
    char     kind[16];
    uint64_t ts_ns;
};

std::string json_escape(const char* s) {
    std::string o;
    for (const char* p = s; *p; ++p) {
        if (*p == '"' || *p == '\\') { o += '\\'; o += *p; }
        else if ((unsigned char)*p >= 0x20) o += *p;
    }
    return o;
}

struct Args {
    uint32_t rate        = 5'000;
    uint32_t participants = 6;
    int      fps         = 20;
    uint32_t mid         = 32'768;
    bool     start_paused = false;
};

Args parse_args(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        std::string s = argv[i];
        auto next = [&] { return (i + 1 < argc) ? argv[++i] : ""; };
        if      (s == "--rate")         a.rate = (uint32_t)std::stoul(next());
        else if (s == "--participants") a.participants = (uint32_t)std::stoul(next());
        else if (s == "--fps")          a.fps = std::stoi(next());
        else if (s == "--mid")          a.mid = (uint32_t)std::stoul(next());
        else if (s == "--paused")       a.start_paused = true;
        else if (s == "--help") {
            std::printf("usage: venue [--rate N] [--participants N] [--fps N]\n"
                        "             [--mid TICKS] [--paused]\n\n"
                        "Reads commands on stdin, writes state frames on stdout.\n");
            std::exit(0);
        }
    }
    return a;
}

}  // namespace

int main(int argc, char** argv) {
    const Args args = parse_args(argc, argv);

    OrderGateway::Config gcfg;
    gcfg.num_symbols          = 1;
    gcfg.smp                  = SmpPolicy::CancelNewest;
    gcfg.max_orders_per_book  = 1u << 20;
    // A long-running venue must not grow without bound. Client order ids stay
    // remembered so duplicates are still refused; the heavier per-order state
    // is released once an order can no longer work.
    gcfg.retention            = Retention::SplitKeepClientIds;
    gcfg.reserve_orders       = 1u << 19;

    OrderGateway gw(gcfg);
    MarketDataFeed feed;
    gw.attach_feed(&feed);

    SimConfig scfg;
    scfg.participants = args.participants;
    scfg.rate_per_sec = args.rate;
    scfg.mid          = args.mid;
    MarketSimulator sim(gw, scfg);
    sim.set_running(!args.start_paused);

    gw.open_session(kTraderSession, kTraderAccount);
    sim.prime();

    auto ring = std::make_unique<SpscRing<Command, kCmdRing>>();
    std::atomic<bool> shutdown{false};

    // stdin reader. Blocks on I/O forever, which is exactly why it cannot live
    // on the engine thread.
    std::thread reader([&] {
        char line[512];
        while (std::fgets(line, sizeof line, stdin)) {
            const Command c = parse_command(line);
            if (c.kind == CmdKind::None) continue;
            while (!ring->try_push(c)) std::this_thread::yield();
        }
        shutdown.store(true, std::memory_order_release);
    });

    // ---- engine thread: the only thread that touches the book ---------------
    std::vector<TapeEntry>    tape;
    std::vector<ExecEntry>    execs;
    std::vector<WorkingOrder> working;
    tape.reserve(kTapeSize * 2);
    execs.reserve(kTapeSize * 2);

    // Two histograms, because two different things are worth knowing and
    // blending them would misrepresent both.
    //
    //   gw_lat   time inside OrderGateway for one command. Comparable to
    //            stage 2 of bench_pipeline, and the number that says something
    //            about this system.
    //   loop_lat the whole simulated-client iteration: decide what to send,
    //            bookkeep, then submit. Larger by construction, and NOT a
    //            latency claim about the venue -- a real client's decision
    //            logic is not the exchange's cost.
    // gw_lat is CUMULATIVE, loop_lat is WINDOWED, and the difference is not an
    // oversight. Simulated flow produces thousands of samples a second, so a
    // rolling window keeps it responsive to what the venue is doing now.
    // A human sends an order every few seconds; a 0.2 s window is empty almost
    // always, and the panel would read "no samples" while the trader watched
    // their own order fill. Accumulating is the honest choice for sparse input.
    LatencyHistogram gw_lat;    gw_lat.clear();
    LatencyHistogram loop_lat;  loop_lat.clear();
    LatencyHistogram loop_win;  loop_win.clear();

    uint64_t trader_cl = 0, orders_sent = 0, trades_total = 0, traded_qty = 0;
    uint64_t window_cmds = 0;
    double   mps = 0, window_s = 0;

    const double cpns     = cycles_per_ns();
    const double inv_cpns = 1.0 / cpns;
    const auto   frame    = std::chrono::microseconds(1'000'000 / (args.fps > 0 ? args.fps : 20));
    const auto   t0       = std::chrono::steady_clock::now();
    auto next_frame       = std::chrono::steady_clock::now() + frame;
    uint64_t window_start = now_cycles();
    uint64_t sim_carry_ns = 0;
    uint64_t last_sim     = now_cycles();

    // Drain everything the gateway and feed produced into the terminal's view.
    auto harvest = [&] {
        for (const auto& r : gw.reports()) {
            if (r.session != kTraderSession) continue;   // private to the trader
            ExecEntry e{};
            e.cl = r.cl_ord_id; e.exec_id = r.exec_id;
            e.px = r.price; e.qty = r.qty; e.side = r.side ? r.side : 'B';
            e.ts_ns = r.ts;
            const char* k = "?";
            switch (r.type) {
                case ReportType::Ack:                k = "ACK"; break;
                case ReportType::Reject:             k = "REJECT"; break;
                case ReportType::Fill:               k = "FILL"; break;
                case ReportType::PartialFill:        k = "PARTIAL"; break;
                case ReportType::Rested:             k = "WORKING"; break;
                case ReportType::Cancelled:          k = "CANCELLED"; break;
                case ReportType::Expired:            k = "EXPIRED"; break;
                case ReportType::SelfMatchPrevented: k = "SELF-MATCH"; break;
            }
            std::snprintf(e.kind, sizeof e.kind, "%s", k);
            execs.push_back(e);
            if (execs.size() > kTapeSize) execs.erase(execs.begin());
        }
        gw.clear_reports();

        for (const auto& m : feed.messages()) {
            if (m.type != MdType::Execute) continue;
            ++trades_total;
            traded_qty += m.qty;
            tape.push_back(TapeEntry{m.exec_id, m.price, m.qty, m.aggressor, m.ts});
            if (tape.size() > kTapeSize) tape.erase(tape.begin());
        }
        feed.drain();
    };

    while (!shutdown.load(std::memory_order_relaxed)) {
        // 1. client commands
        Command c;
        while (ring->try_pop(c)) {
            const uint64_t a = now_cycles();
            switch (c.kind) {
                case CmdKind::New: {
                    ClientNewOrder o;
                    o.session = kTraderSession;
                    o.cl_ord_id = ++trader_cl;
                    o.price = c.px; o.qty = c.qty; o.side = c.side; o.type = c.type;
                    o.ts = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now() - t0).count();
                    gw.on_new_order(o);
                    ++orders_sent;
                    break;
                }
                case CmdKind::Cancel: {
                    ClientCancel x;
                    x.session = kTraderSession;
                    x.cl_ord_id = ++trader_cl;
                    x.orig_cl_ord_id = c.cl;
                    gw.on_cancel(x);
                    break;
                }
                case CmdKind::CancelAll: {
                    // Snapshot the ids first: cancelling mutates the map we'd
                    // otherwise be iterating.
                    std::vector<uint64_t> mine;
                    for (const auto& w : working) mine.push_back(w.cl);
                    for (uint64_t cl : mine) {
                        ClientCancel x;
                        x.session = kTraderSession;
                        x.cl_ord_id = ++trader_cl;
                        x.orig_cl_ord_id = cl;
                        gw.on_cancel(x);
                    }
                    break;
                }
                case CmdKind::Sim:
                    if (c.run >= 0) sim.set_running(c.run != 0);
                    if (c.has_rate) sim.set_rate(c.rate);
                    break;
                case CmdKind::Reset:
                    sim.withdraw_all();
                    tape.clear(); execs.clear();
                    gw_lat.clear();
                    loop_lat.clear(); loop_win.clear();
                    trades_total = 0; traded_qty = 0;
                    sim.prime();
                    break;
                default: break;
            }
            const uint64_t ns = (uint64_t)((now_cycles() - a) * inv_cpns);
            gw_lat.record(ns);
            ++window_cmds;
            harvest();
        }

        // 2. simulated flow, paced against elapsed time so the configured rate
        //    means orders per second rather than orders per loop iteration.
        // rate 0 means UNTHROTTLED, not stopped. Guarding on `rate() > 0`
        // made the MAX button silently freeze the market: the simulator was
        // running, the venue was healthy, and no orders were ever generated.
        if (sim.running() && sim.rate() == 0) {
            // As fast as the loop allows, in bounded chunks so the frame
            // publisher and inbound commands still get a turn.
            for (uint32_t i = 0; i < 4096; ++i) {
                const uint64_t a = now_cycles();
                sim.step(1);
                const uint64_t ns = (uint64_t)((now_cycles() - a) * inv_cpns);
                loop_lat.record(ns);
                loop_win.record(ns);
                ++window_cmds;
            }
            harvest();
            last_sim = now_cycles();
        } else if (sim.running() && sim.rate() > 0) {
            const uint64_t nowc = now_cycles();
            const uint64_t elapsed_ns = (uint64_t)((nowc - last_sim) * inv_cpns);
            last_sim = nowc;
            sim_carry_ns += elapsed_ns;
            const uint64_t per_order_ns = 1'000'000'000ull / sim.rate();
            uint32_t budget = (uint32_t)(sim_carry_ns / (per_order_ns ? per_order_ns : 1));
            if (budget > 20'000) budget = 20'000;   // cap a catch-up burst
            if (budget) {
                sim_carry_ns -= (uint64_t)budget * per_order_ns;
                for (uint32_t i = 0; i < budget; ++i) {
                    const uint64_t a = now_cycles();
                    sim.step(1);
                    const uint64_t ns = (uint64_t)((now_cycles() - a) * inv_cpns);
                    loop_lat.record(ns);
                    loop_win.record(ns);
                    ++window_cmds;
                }
                harvest();
            }
        } else {
            last_sim = now_cycles();
        }

        // 3. frame
        if (std::chrono::steady_clock::now() < next_frame) {
            if (!sim.running()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        next_frame += frame;

        const uint64_t nowc = now_cycles();
        const double win = (nowc - window_start) * inv_cpns / 1e9;
        if (win > 0.20) {
            mps = window_cmds / win;
            window_s = win;
            window_start = nowc;
            window_cmds = 0;
            loop_lat = loop_win;    // publish the window, then start a new one
            loop_win.clear();
        }

        // Rebuild the trader's working orders from the book: the gateway knows
        // the mapping, the book knows what is still resting, and asking both is
        // cheaper and less error-prone than maintaining a shadow copy.
        // Rebuilt each frame from the two components that already know: the
        // gateway holds the id mapping, the book holds what is still resting.
        // A shadow copy would be faster and would eventually disagree with one
        // of them; this cannot. The scan is O(orders this trader has ever
        // sent), which is fine for a human and would need revisiting for an
        // algorithmic client.
        working.clear();
        for (uint64_t cl = 1; cl <= trader_cl && working.size() < 256; ++cl) {
            const uint64_t exch = gw.exchange_id_for(kTraderSession, cl);
            if (!exch) continue;
            const auto info = gw.engine().book().order_info(exch);
            if (!info.valid || info.qty == 0) continue;
            WorkingOrder w{};
            w.cl = cl; w.exch = exch;
            w.px = info.price; w.leaves = info.qty; w.side = info.side;
            working.push_back(w);
        }

        // Aggregate the top of book into display depth.
        DepthLevel bids[kDepthLevels]{}, asks[kDepthLevels]{};
        size_t nb = 0, na = 0;
        {
            const OrderBook& b = gw.engine().book();
            int32_t px = b.best_bid(0);
            while (px >= 0 && nb < kDepthLevels) {
                bids[nb++] = {(uint32_t)px, (uint32_t)b.qty_at(0, 'B', (uint32_t)px),
                              b.orders_at(0, 'B', (uint32_t)px)};
                px = b.next_price_below(0, 'B', (uint32_t)px);
            }
            px = b.best_ask(0);
            while (px >= 0 && na < kDepthLevels) {
                asks[na++] = {(uint32_t)px, (uint32_t)b.qty_at(0, 'S', (uint32_t)px),
                              b.orders_at(0, 'S', (uint32_t)px)};
                px = b.next_price_above(0, 'S', (uint32_t)px);
            }
        }

        const OrderBook& book = gw.engine().book();
        const int32_t bid = book.best_bid(0), ask = book.best_ask(0);
        const double uptime =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

        std::string o;
        o.reserve(8192);
        char buf[512];
        auto add = [&](const char* fmt, auto... vs) {
            std::snprintf(buf, sizeof buf, fmt, vs...);
            o += buf;
        };

        add("{\"t\":%.3f", uptime);
        add(",\"bid\":%d,\"ask\":%d", bid, ask);
        add(",\"spread\":%d", (bid >= 0 && ask >= 0) ? ask - bid : -1);
        add(",\"mid\":%.1f", (bid >= 0 && ask >= 0) ? (bid + ask) / 2.0 : 0.0);

        o += ",\"bids\":[";
        for (size_t i = 0; i < nb; ++i) {
            if (i) o += ',';
            add("[%u,%u,%u]", bids[i].px, bids[i].qty, bids[i].orders);
        }
        o += "],\"asks\":[";
        for (size_t i = 0; i < na; ++i) {
            if (i) o += ',';
            add("[%u,%u,%u]", asks[i].px, asks[i].qty, asks[i].orders);
        }
        o += "]";

        o += ",\"tape\":[";
        for (size_t i = 0; i < tape.size(); ++i) {
            if (i) o += ',';
            add("{\"id\":%" PRIu64 ",\"px\":%u,\"qty\":%u,\"aggr\":\"%c\"}",
                tape[i].exec_id, tape[i].px, tape[i].qty, (char)tape[i].aggressor);
        }
        o += "]";

        o += ",\"working\":[";
        for (size_t i = 0; i < working.size(); ++i) {
            if (i) o += ',';
            add("{\"cl\":%" PRIu64 ",\"exch\":%" PRIu64 ",\"px\":%u,"
                "\"leaves\":%u,\"side\":\"%c\"}",
                working[i].cl, working[i].exch, working[i].px,
                working[i].leaves, (char)working[i].side);
        }
        o += "]";

        o += ",\"execs\":[";
        for (size_t i = 0; i < execs.size(); ++i) {
            if (i) o += ',';
            add("{\"cl\":%" PRIu64 ",\"exec\":%" PRIu64 ",\"px\":%u,\"qty\":%u,"
                "\"side\":\"%c\",\"kind\":\"%s\"}",
                execs[i].cl, execs[i].exec_id, execs[i].px, execs[i].qty,
                (char)execs[i].side, json_escape(execs[i].kind).c_str());
        }
        o += "]";

        add(",\"stats\":{\"orders\":%" PRIu64 ",\"trades\":%" PRIu64
            ",\"traded_qty\":%" PRIu64 ",\"mps\":%.0f,\"window_s\":%.2f",
            gw.orders_accepted(), trades_total, traded_qty, mps, window_s);
        add(",\"resting\":%" PRIu64 ",\"tracked\":%zu",
            book.live_orders(), gw.tracked_orders());
        add(",\"depth_bids\":%zu,\"depth_asks\":%zu", nb, na);
        // Gateway command latency: order in, book updated, reports emitted.
        add(",\"lat\":{\"n\":%" PRIu64 ",\"mean\":%.1f,\"p50\":%" PRIu64
            ",\"p95\":%" PRIu64 ",\"p99\":%" PRIu64 ",\"p999\":%" PRIu64
            ",\"max\":%" PRIu64 "}",
            gw_lat.count, gw_lat.mean(), gw_lat.percentile(0.50),
            gw_lat.percentile(0.95), gw_lat.percentile(0.99),
            gw_lat.percentile(0.999), gw_lat.max_ns);
        // Reported separately and labelled as such: this includes the simulated
        // client's own decision logic, which is not the venue's cost.
        add(",\"sim_lat\":{\"n\":%" PRIu64 ",\"p50\":%" PRIu64
            ",\"p99\":%" PRIu64 "}",
            loop_lat.count, loop_lat.percentile(0.50), loop_lat.percentile(0.99));
        add(",\"executions\":%" PRIu64 ",\"smp\":%" PRIu64 "}",
            gw.engine().exec_count(), gw.engine().smp_events());

        add(",\"sim\":{\"running\":%s,\"rate\":%u,\"participants\":%u,"
            "\"commands\":%" PRIu64 ",\"mid\":%d}",
            sim.running() ? "true" : "false", sim.rate(), sim.participants(),
            sim.commands(), sim.model_mid());
        add(",\"trader\":{\"session\":%u,\"orders\":%" PRIu64 "}",
            kTraderSession, orders_sent);
        add(",\"crossed\":%s", book.crossed(0) ? "true" : "false");
        o += "}\n";

        std::fwrite(o.data(), 1, o.size(), stdout);
        std::fflush(stdout);
    }

    shutdown.store(true);
    if (reader.joinable()) reader.detach();
    return 0;
}
