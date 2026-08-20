// bench_match.cpp — matching engine latency, per operation.
//
// This measures the *venue* path (client order in, executions out), which is a
// different system from the feed-handler path measured by bench_main.cpp. The
// two are not comparable and are deliberately not reported together: one
// reconstructs somebody else's book from their event stream, the other decides
// what trades.
//
// Operations are timed separately because they cost different amounts and hide
// each other when blended. An add that rests touches one price level. An
// aggressive order that sweeps six levels does six times the work plus six
// trade emissions. A single "order latency" figure averaged over a realistic
// mix tells you almost nothing about either.
//
// No optimization has been applied to this path yet. These numbers exist so
// that any later change has something to be measured against.

#include <algorithm>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include "md/exchange.hpp"
#include "md/latency.hpp"
#include "md/tsc.hpp"

using namespace md;

namespace {

struct Args {
    size_t   orders     = 500'000;
    uint32_t book_depth = 40;      // price levels populated either side
    uint32_t max_qty    = 100;
    bool     cdf        = false;
};

Args parse(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        std::string s = argv[i];
        auto next = [&] { return (i + 1 < argc) ? argv[++i] : ""; };
        if      (s == "--orders") a.orders = std::stoull(next());
        else if (s == "--depth")  a.book_depth = (uint32_t)std::stoul(next());
        else if (s == "--cdf")    a.cdf = true;
        else if (s == "--help") {
            std::printf("usage: bench_match [--orders N] [--depth N] [--cdf]\n");
            std::exit(0);
        }
    }
    return a;
}

constexpr uint32_t kMid = 32768;

// Time one operation, honestly, on a coarse-timer platform: sum the individual
// intervals over a batch rather than measuring the wall span, which would
// include everything between them. Same approach the feed-handler benchmark
// uses, for the same reason.
struct OpTimer {
    LatencyRecorder rec;
    size_t          batch;
    uint64_t        accum = 0;
    size_t          n = 0;

    explicit OpTimer(size_t capacity, size_t b)
        : rec(capacity / b + 2, static_cast<double>(b)), batch(b) {}

    inline void add(uint64_t cycles) {
        if (batch == 1) { rec.record(cycles); return; }
        accum += cycles;
        if (++n == batch) { rec.record(accum); accum = 0; n = 0; }
    }
};

}  // namespace

int main(int argc, char** argv) {
    const Args args = parse(argc, argv);
    const size_t batch = suggested_batch();

    std::printf("== matching engine benchmark ==\n");
    std::printf("timer: %s | %.3f ticks/ns | resolution %.2f ns\n",
                timer_name(), cycles_per_ns(), timer_resolution_ns());
    if (timer_is_coarse()) {
        std::printf("\n  note: one timer tick is %.1f ns, too coarse to time a\n"
                    "  single operation. Summing %zu intervals per sample, so\n"
                    "  quantization error is ~%.2f ns. Medians are trustworthy;\n"
                    "  the extreme tail is smoothed by averaging.\n",
                    timer_resolution_ns(), batch, timer_resolution_ns() / batch);
    }
    std::printf("\nworkload: %zu orders, %u levels populated per side\n\n",
                args.orders, args.book_depth);

    std::mt19937_64 rng(0xA11CE);
    auto uni = [&](uint32_t n) { return (uint32_t)(rng() % n); };

    // ---- 1. add: non-marketable limit orders that rest -----------------------
    {
        MatchingEngine e(1u << 21, 1);
        OpTimer t(args.orders, batch);
        uint64_t id = 1;
        // Warm the pool and the level arrays so the first samples aren't
        // measuring page faults.
        for (int i = 0; i < 4096; ++i)
            e.submit(NewOrder{id++, 0, kMid - 500 - uni(100), 10, 0, 0,
                              OrderType::Limit, 'B'});
        e.clear_output();

        for (size_t i = 0; i < args.orders; ++i) {
            const bool buy = rng() & 1;
            const uint32_t px = buy ? kMid - 1 - uni(args.book_depth)
                                    : kMid + 1 + uni(args.book_depth);
            NewOrder o{id++, 0, px, 1 + uni(args.max_qty), 0, 0,
                       OrderType::Limit, uint8_t(buy ? 'B' : 'S')};
            const uint64_t a = now_cycles();
            e.submit(o);
            t.add(now_cycles() - a);
            e.clear_output();
        }
        LatencyRecorder::print("add (rests)", t.rec.summarize());
        std::printf("  resting orders: %llu\n\n",
                    (unsigned long long)e.book().live_orders());
    }

    // ---- 2. cancel -----------------------------------------------------------
    {
        MatchingEngine e(1u << 21, 1);
        std::vector<uint64_t> ids;
        ids.reserve(args.orders + 4096);
        uint64_t id = 1;
        for (size_t i = 0; i < args.orders + 4096; ++i) {
            const bool buy = rng() & 1;
            const uint32_t px = buy ? kMid - 1 - uni(args.book_depth)
                                    : kMid + 1 + uni(args.book_depth);
            e.submit(NewOrder{id, 0, px, 1 + uni(args.max_qty), 0, 0,
                              OrderType::Limit, uint8_t(buy ? 'B' : 'S')});
            ids.push_back(id++);
            e.clear_output();
        }
        std::shuffle(ids.begin(), ids.end(), rng);  // cancel in random order

        OpTimer t(args.orders, batch);
        for (size_t i = 0; i < args.orders; ++i) {
            const uint64_t a = now_cycles();
            e.cancel(ids[i]);
            t.add(now_cycles() - a);
            e.clear_output();
        }
        LatencyRecorder::print("cancel", t.rec.summarize());
        std::printf("\n");
    }

    // ---- 3. match: aggressive orders that cross ------------------------------
    // Each aggressive order is preceded by replenishment so the book cannot be
    // drained. Only the aggressive submit is timed.
    for (uint32_t levels : {1u, 3u, 10u}) {
        MatchingEngine e(1u << 21, 1);
        uint64_t id = 1;
        const size_t iters = std::min<size_t>(args.orders, 200'000);
        OpTimer t(iters, batch);
        uint64_t fills = 0;

        for (size_t i = 0; i < iters; ++i) {
            // Rebuild `levels` offers of 10 each, starting at the touch.
            for (uint32_t L = 0; L < levels; ++L)
                e.submit(NewOrder{id++, 0, kMid + L, 10, 0, 0,
                                  OrderType::Limit, 'S'});
            e.clear_output();

            // Buy exactly enough to consume all of them: a 1-level sweep does
            // one fill, a 10-level sweep does ten.
            NewOrder aggressive{id++, 0, kMid + levels, 10 * levels, 0, 0,
                                OrderType::Limit, 'B'};
            const uint64_t a = now_cycles();
            e.submit(aggressive);
            t.add(now_cycles() - a);
            fills += e.trades().size();
            e.clear_output();
        }
        char label[64];
        std::snprintf(label, sizeof label, "match (%u level%s)", levels,
                      levels == 1 ? "" : "s");
        LatencyRecorder::print(label, t.rec.summarize());
        std::printf("  %.2f fills per order\n", (double)fills / iters);
        if (args.cdf) t.rec.print_cdf(label);
        std::printf("\n");
    }

    // ---- 4. throughput on a realistic mix ------------------------------------
    // Not a latency figure: wall-clock over a mixed stream, with no per-order
    // instrumentation, so measurement overhead is out of the number entirely.
    {
        MatchingEngine e(1u << 21, 1);
        std::vector<uint64_t> live;
        live.reserve(1u << 18);
        uint64_t id = 1;
        const size_t n = args.orders;

        const uint64_t t0 = now_cycles();
        for (size_t i = 0; i < n; ++i) {
            const int roll = (int)uni(100);
            if (roll < 20 && !live.empty()) {
                const size_t k = uni((uint32_t)live.size());
                e.cancel(live[k]);
                live[k] = live.back();
                live.pop_back();
            } else {
                const bool buy = rng() & 1;
                const bool aggressive = roll >= 88;
                const uint32_t px = aggressive
                    ? (buy ? kMid + 2 : kMid - 2)   // crosses the spread
                    : (buy ? kMid - 1 - uni(args.book_depth)
                           : kMid + 1 + uni(args.book_depth));
                NewOrder o{id, 0, px, 1 + uni(args.max_qty), 0, 0,
                           OrderType::Limit, uint8_t(buy ? 'B' : 'S')};
                e.submit(o);
                if (e.book().has_order(id)) live.push_back(id);
                ++id;
            }
            e.clear_output();
        }
        const double secs = cycles_to_ns(now_cycles() - t0) / 1e9;
        std::printf("-- mixed stream (80%% passive / 12%% aggressive / 20%% cancel) --\n");
        std::printf("  throughput:  %.2f M orders/s over %.3f s\n", n / secs / 1e6, secs);
        std::printf("  executions:  %llu totalling %llu units\n",
                    (unsigned long long)e.exec_count(),
                    (unsigned long long)e.trade_qty());
        std::printf("  book:        %llu resting, bid %d / ask %d, %s\n",
                    (unsigned long long)e.book().live_orders(),
                    e.book().best_bid(0), e.book().best_ask(0),
                    e.book().crossed(0) ? "CROSSED (BUG)" : "uncrossed");
        std::printf("  anomalies:   %llu\n", (unsigned long long)e.book_anomalies());
    }
    std::printf("\n");
    return 0;
}
