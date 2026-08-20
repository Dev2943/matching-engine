// stream_main.cpp — the engine as a long-running service, for the dashboard.
//
// Same pipeline as bench_main, three differences:
//   1. it runs forever, looping the feed, instead of stopping after N messages
//   2. a publisher thread emits NDJSON on stdout at a fixed frame rate
//   3. per-symbol seqlocks, so the UI can show a book for each symbol
//
// The publisher is a *reader*, exactly like the slow consumer in the benchmark.
// It never blocks the book thread, never applies backpressure, and if it stalls
// (a slow pipe, a paused terminal, a browser tab in the background) the engine
// does not notice. That property is the demo.
//
// Output is newline-delimited JSON on stdout so any backend can consume it by
// spawning the process and reading lines. No HTTP server, no WebSocket library,
// no dependency added to the engine.

#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "md/affinity.hpp"
#include "md/feed_gen.hpp"
#include "md/live_stats.hpp"
#include "md/order_book.hpp"
#include "md/protocol.hpp"
#include "md/seqlock.hpp"
#include "md/spsc_ring.hpp"
#include "md/tsc.hpp"

using namespace md;

namespace {

// A long-running service absorbs OS scheduling hiccups the benchmark never
// sees. 64Ki slots is ~5 ms of headroom at 12 M msg/s.
constexpr size_t kRingSize = 1u << 16;

inline void cpu_relax() {
#if defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#endif
}

// Pushed through the ring at a feed boundary so the book thread -- the only
// thread that owns the book -- performs the reset itself.
constexpr uint8_t kSessionReset = 'R';

struct Args {
    uint16_t symbols   = 4;
    double   rate      = 8.0;    // M msg/s; 0 = unpaced
    int      fps       = 30;     // dashboard frames per second
    size_t   max_live  = 400'000; // steady-state resting order population
};

Args parse(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        std::string s = argv[i];
        auto next = [&]() -> std::string { return (i + 1 < argc) ? argv[++i] : ""; };
        if      (s == "--symbols")   a.symbols  = (uint16_t)std::stoul(next());
        else if (s == "--rate")      a.rate     = std::stod(next());
        else if (s == "--fps")       a.fps      = std::stoi(next());
        else if (s == "--max-live")  a.max_live = std::stoull(next());
        else if (s == "--help") {
            std::printf("usage: stream [--symbols N] [--rate M] [--fps N]\n"
                        "              [--max-live N]\n\n"
                        "Emits one JSON object per line on stdout.\n"
                        "--max-live caps the resting order population so the\n"
                        "feed runs in steady state indefinitely.\n");
            std::exit(0);
        }
    }
    return a;
}

// Minimal JSON string escaping is unnecessary here -- every field we emit is a
// number or a fixed identifier. Keeping it that way avoids a dependency.
void emit_frame(const EngineStats& st, const TopOfBook* tob, uint16_t nsym,
                double uptime_s) {
    std::string o;
    o.reserve(2048);
    char buf[256];

    auto add = [&](const char* fmt, auto... vs) {
        std::snprintf(buf, sizeof buf, fmt, vs...);
        o += buf;
    };

    o += "{\"t\":";
    add("%.3f", uptime_s);
    add(",\"applied\":%" PRIu64, st.applied);
    add(",\"mps\":%.0f", st.msgs_per_sec);
    add(",\"live_orders\":%" PRIu64, st.live_orders);
    add(",\"stale_refs\":%" PRIu64, st.stale_refs);
    add(",\"ring_depth\":%u", st.ring_depth);
    add(",\"ring_cap\":%u", st.ring_capacity);
    add(",\"backpressure\":%" PRIu64, st.backpressure);
    add(",\"backpressure_window\":%" PRIu64, st.backpressure_window);
    add(",\"publishes\":%" PRIu64, st.publishes);
    add(",\"suppressed\":%" PRIu64, st.suppressed);

    // The headline claim, computed where the numbers live.
    const uint64_t tot = st.publishes + st.suppressed;
    add(",\"suppress_pct\":%.2f", tot ? 100.0 * st.suppressed / tot : 0.0);
    add(",\"session\":%" PRIu64, st.session);
    add(",\"window_s\":%.3f", st.window_s);
    // A saturated ring means the requested rate exceeds what the engine can
    // service. Queueing delay then measures ring depth over service rate --
    // Little's law, not the engine. Say so rather than reporting the number as
    // if it meant something.
    const bool sat = st.ring_capacity &&
                     st.ring_depth > st.ring_capacity / 2;
    add(",\"saturated\":%s", sat ? "true" : "false");
    add(",\"ring_pct\":%.1f",
        st.ring_capacity ? 100.0 * st.ring_depth / st.ring_capacity : 0.0);

    auto hist = [&](const char* name, const LatencyHistogram& h) {
        add(",\"%s\":{", name);
        add("\"n\":%" PRIu64, h.count);
        add(",\"mean\":%.1f", h.mean());
        add(",\"p50\":%" PRIu64, h.percentile(0.50));
        add(",\"p90\":%" PRIu64, h.percentile(0.90));
        add(",\"p99\":%" PRIu64, h.percentile(0.99));
        add(",\"p999\":%" PRIu64, h.percentile(0.999));
        add(",\"max\":%" PRIu64, h.max_ns);
        o += ",\"buckets\":[";
        for (uint32_t i = 0; i < kHistBuckets; ++i) {
            if (i) o += ',';
            add("%u", h.bucket[i]);
        }
        o += "]}";
    };
    hist("service", st.service);
    hist("tick_to_book", st.tick_to_book);

    o += ",\"books\":[";
    for (uint16_t s = 0; s < nsym; ++s) {
        if (s) o += ',';
        add("{\"sym\":%u", s);
        add(",\"bid\":%d", tob[s].bid_px);
        add(",\"ask\":%d", tob[s].ask_px);
        add(",\"bid_qty\":%" PRIu64, tob[s].bid_qty);
        add(",\"ask_qty\":%" PRIu64, tob[s].ask_qty);
        add(",\"spread\":%d",
            (tob[s].bid_px >= 0 && tob[s].ask_px >= 0)
                ? tob[s].ask_px - tob[s].bid_px : -1);
        o += '}';
    }
    o += "]}\n";

    std::fwrite(o.data(), 1, o.size(), stdout);
    std::fflush(stdout);
}

}  // namespace

int main(int argc, char** argv) {
    const Args args = parse(argc, argv);

    FeedConfig fc;
    fc.symbols  = args.symbols;
    fc.max_live = args.max_live;

    OrderBook book(1u << 20, args.symbols);
    auto ring = std::make_unique<SpscRing<Event, kRingSize>>();

    // One seqlock per symbol so the UI can render every book, and a separate
    // one for stats. Both are conflating: a reader that misses a frame sees the
    // next one, never a backlog.
    std::array<Seqlock<TopOfBook>, kMaxSymbols> tob;
    Seqlock<EngineStats> stats;

    std::atomic<bool> shutdown{false};
    std::atomic<uint64_t> backpressure{0};

    std::thread ingress([&] {
        place_current_thread(-1);
        const double cyc_per_msg =
            args.rate > 0.0 ? cycles_per_ns() * 1000.0 / args.rate : 0.0;
        uint64_t origin = now_cycles(), sent = 0, spins = 0, pushed = 0;
        Event e{};

        // Generate live rather than replaying a buffer. A replay would re-use
        // order ids that are still resting, corrupting the book; resetting at
        // each wrap instead makes the book visibly restart several times a
        // second. Generation costs ~61 ns/msg, comfortably under the engine's
        // service time, and the encode/decode round trip is preserved so the
        // wire protocol is still genuinely exercised.
        FeedGenerator gen(fc);
        uint8_t msg[kMaxMsgBytes];

        // One message at a time, deliberately. Generating into a 64 KiB chunk
        // first was ~2300 messages of work in a burst -- roughly 58 us during
        // which nothing was pushed -- after which the producer dumped the whole
        // chunk into the ring at once to catch up on its pacing schedule. The
        // ring flooded, the consumer drained it at ~40 ns per message, and
        // every message in the burst inherited that wait. It showed up as a
        // tick-to-book p50 of 14 us against a service time of 40 ns, with the
        // ring apparently empty, because the spikes fell between depth samples.
        while (!shutdown.load(std::memory_order_relaxed)) {
            const size_t len = gen.emit(msg);
            const size_t n = decode(msg, len, e);
            if (!n) break;

            if (cyc_per_msg > 0.0) {
                const uint64_t due =
                    origin + static_cast<uint64_t>(cyc_per_msg * sent);
                const uint64_t nowc = now_cycles();
                if (nowc < due) {
                    while (now_cycles() < due) cpu_relax();
                } else if (nowc - due > static_cast<uint64_t>(cyc_per_msg * 256)) {
                    // Behind schedule. Do NOT try to catch up.
                    //
                    // The OS will deschedule this thread for milliseconds at a
                    // time -- unavoidable with two spinning threads and a
                    // browser on four cores. Coming back and sprinting to
                    // restore the average rate floods the ring, and every
                    // message in that burst inherits the drain time. It shows
                    // up as a tick-to-book histogram that is flat across three
                    // decades: one message waited zero slots, the next one, the
                    // next two. The median swings between 224 ns and 1.8 ms
                    // frame to frame while service time never moves.
                    //
                    // Dropping the missed messages instead of bursting keeps
                    // arrivals smooth. The average rate dips slightly after a
                    // stall, which is honest, rather than the latency
                    // distribution exploding, which is not.
                    origin = nowc;
                    sent = 0;
                }
            }
            ++sent;
            e.ingress = now_cycles();
            while (!ring->try_push(e)) { cpu_relax(); ++spins; }
            // Cadence keyed to a counter that never resets. `sent` is zeroed
            // by the pacer's resync, so gating on it meant the store silently
            // stopped happening in exactly the oversubscribed case this counter
            // exists to report.
            if ((++pushed & 8191) == 0)
                backpressure.store(spins, std::memory_order_relaxed);
        }
    });

    std::thread book_thread([&] {
        place_current_thread(-1);
        Event e{};
        uint64_t seq = 0, pub = 0, suppressed = 0, applied = 0;
        uint64_t last_epoch[kMaxSymbols];
        for (auto& v : last_epoch) v = UINT64_MAX;

        EngineStats st{};
        st.service.clear();
        st.tick_to_book.clear();
        st.ring_capacity = kRingSize;

        // Histograms accumulate into `cur` and are published at window
        // boundaries, then cleared. Cumulative-since-startup percentiles look
        // fine for ten seconds and then freeze -- a viewer watching a live
        // dashboard would see numbers that no longer respond to anything.
        // Each published frame describes the last window, not all of history.
        LatencyHistogram cur_svc, cur_t2b;
        cur_svc.clear();
        cur_t2b.clear();

        const double cpns     = cycles_per_ns();
        const double inv_cpns = 1.0 / cpns;
        uint64_t window_start = now_cycles(), window_msgs = 0, session = 0;
        uint64_t bp_prev = 0;

        while (!shutdown.load(std::memory_order_relaxed)) {
            if (!ring->try_pop(e)) { cpu_relax(); continue; }

            if (e.type == kSessionReset) {
                book.reset();
                for (auto& v : last_epoch) v = UINT64_MAX;
                ++session;
                continue;
            }

            const uint64_t popped = now_cycles();
            book.apply(e);
            const uint64_t done = now_cycles();
            ++applied;
            ++window_msgs;

            // Multiply by a precomputed reciprocal. Two floating-point
            // divisions per message is real work on the hot path, and it was
            // inflating the very latency being reported.
            cur_svc.record(static_cast<uint64_t>((done - popped) * inv_cpns));
            cur_t2b.record(static_cast<uint64_t>((done - e.ingress) * inv_cpns));

            const uint64_t ep = book.tob_epoch(e.symbol);
            if (ep != last_epoch[e.symbol]) {
                last_epoch[e.symbol] = ep;
                TopOfBook t = book.top(e.symbol);
                t.seq = ++seq;
                t.exch_ts = e.exch_ts;
                tob[e.symbol].store(t);
                ++pub;
            } else {
                ++suppressed;
            }

            // Refresh the stats snapshot ~1000x/sec worth of messages. Doing it
            // per-message would put a seqlock store of a 600-byte struct on the
            // hot path for no benefit -- the UI samples at 30 Hz.
            if ((applied & 8191) == 0) {
                const uint64_t nowc = now_cycles();
                const double elapsed_s = (nowc - window_start) * inv_cpns / 1e9;
                if (elapsed_s > 0.25) {
                    st.msgs_per_sec  = window_msgs / elapsed_s;
                    st.service       = cur_svc;   // publish the window
                    st.tick_to_book  = cur_t2b;
                    st.window_s      = elapsed_s;
                    cur_svc.clear();              // and start a fresh one
                    cur_t2b.clear();
                    const uint64_t bp_now =
                        backpressure.load(std::memory_order_relaxed);
                    st.backpressure_window = bp_now - bp_prev;
                    bp_prev = bp_now;
                    window_start = nowc;
                    window_msgs  = 0;
                }
                st.applied     = applied;
                st.publishes   = pub;
                st.suppressed  = suppressed;
                st.live_orders = book.live_orders();
                st.stale_refs  = book.unmatched();
                st.ring_depth  = static_cast<uint32_t>(ring->size());
                st.backpressure = backpressure.load(std::memory_order_relaxed);
                st.seq         = applied;
                st.session     = session;
                stats.store(st);
            }
        }
    });

    // Publisher. A reader like any other -- if this thread is descheduled, or
    // the pipe blocks because nothing is consuming stdout, the engine keeps
    // running at full rate and this simply misses frames.
    const auto frame = std::chrono::microseconds(1000000 / (args.fps > 0 ? args.fps : 30));
    const auto t0 = std::chrono::steady_clock::now();
    EngineStats snap{};
    TopOfBook books[kMaxSymbols]{};

    while (true) {
        std::this_thread::sleep_for(frame);
        if (!stats.try_load(snap)) continue;  // raced the writer; next frame
        if (snap.applied == 0) continue;      // engine still warming up
        for (uint16_t s = 0; s < args.symbols; ++s)
            tob[s].try_load(books[s]);

        const double uptime =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
                .count();
        emit_frame(snap, books, args.symbols, uptime);
    }

    shutdown.store(true);
    ingress.join();
    book_thread.join();
    return 0;
}
