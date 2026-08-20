// bench_pipeline.cpp — where does the time actually go?
//
// bench_match.cpp measures the matching engine alone. That is the number that
// belongs in a claim about matching, but it is not the number a client
// experiences: a real order also pays for session lookup, id translation,
// validation, execution reporting, and market data publication.
//
// So the same order flow is run through four progressively complete stacks.
// Each stage adds exactly one layer, and the difference between consecutive
// stages is that layer's cost. Reporting only the fastest configuration would
// be dishonest; reporting only the slowest would hide where the time goes.
//
//   1  engine            submit() straight into MatchingEngine
//   2  + gateway         through OrderGateway: sessions, id mapping, reports
//   3  + market data     gateway with a MarketDataFeed attached
//   4  + subscriber      feed replayed into a BookReplicator
//
// Stage 4 is not something a venue pays for -- the subscriber runs elsewhere --
// but it is what an end-to-end demo costs when everything shares one process,
// and the terminal will sit exactly there.
//
// The workload is identical across stages: same seed, same orders, same book
// shape. Anything else and the comparison means nothing.

#include <algorithm>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include "md/gateway.hpp"
#include "md/latency.hpp"
#include "md/market_data.hpp"
#include "md/tsc.hpp"

using namespace md;

namespace {

constexpr uint32_t kMid = 32768;

struct Args {
    size_t   reps      = 5;
    size_t   orders    = 300'000;
    uint32_t depth     = 40;
    uint32_t sessions  = 4;
    int      aggressive_pct = 12;
    int      cancel_pct     = 20;
    bool     cdf       = false;
};

Args parse(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        std::string s = argv[i];
        auto next = [&] { return (i + 1 < argc) ? argv[++i] : ""; };
        if      (s == "--orders")     a.orders = std::stoull(next());
        else if (s == "--reps")       a.reps   = std::stoull(next());
        else if (s == "--depth")      a.depth  = (uint32_t)std::stoul(next());
        else if (s == "--sessions")   a.sessions = (uint32_t)std::stoul(next());
        else if (s == "--aggressive") a.aggressive_pct = std::stoi(next());
        else if (s == "--cdf")        a.cdf = true;
        else if (s == "--help") {
            std::printf("usage: bench_pipeline [--orders N] [--reps N]\n"
                        "                      [--depth N] [--sessions N]\n"
                        "                      [--aggressive PCT] [--cdf]\n");
            std::exit(0);
        }
    }
    return a;
}

// One command in the synthetic flow. Generated once and replayed identically
// through every stage, so the stages differ only in what they do with it.
struct Cmd {
    uint64_t  cl_ord_id;
    uint64_t  cancel_target;   // 0 unless this is a cancel
    SessionId session;
    uint32_t  price;
    uint32_t  qty;
    uint8_t   side;
    OrderType type;
    bool      is_cancel;
};

std::vector<Cmd> build_workload(const Args& a) {
    std::vector<Cmd> out;
    out.reserve(a.orders);
    std::mt19937_64 rng(0xBEEF1234);
    auto uni = [&](uint32_t n) { return (uint32_t)(rng() % n); };

    // Track what each session has working so cancels name real orders. This
    // mirrors the gateway's own view, so the generated cancels are the ones a
    // real client would send rather than a stream of misses.
    std::vector<std::vector<uint64_t>> live(a.sessions + 1);
    uint64_t cl = 1;

    for (size_t i = 0; i < a.orders; ++i) {
        Cmd c{};
        c.session = 1 + uni(a.sessions);
        const int roll = (int)uni(100);

        if (roll < a.cancel_pct && !live[c.session].empty()) {
            const size_t k = uni((uint32_t)live[c.session].size());
            c.is_cancel = true;
            c.cancel_target = live[c.session][k];
            c.cl_ord_id = cl++;
            live[c.session][k] = live[c.session].back();
            live[c.session].pop_back();
        } else {
            const bool buy = rng() & 1;
            const bool aggressive = roll >= (100 - a.aggressive_pct);
            c.cl_ord_id = cl;
            c.side = buy ? 'B' : 'S';
            c.type = OrderType::Limit;
            c.price = aggressive ? (buy ? kMid + 3 : kMid - 3)
                                 : (buy ? kMid - 1 - uni(a.depth)
                                        : kMid + 1 + uni(a.depth));
            c.qty = 1 + uni(100);
            if (!aggressive) live[c.session].push_back(cl);
            ++cl;
        }
        out.push_back(c);
    }
    return out;
}

struct Result {
    LatencyRecorder::Summary lat;
    double   mops;        // million commands per second
    uint64_t executions;
    uint64_t traded;
    uint64_t resting;
    uint64_t md_messages;
};

// Time one command; batch on coarse-timer platforms so the per-operation
// figure isn't quantized to whole timer ticks.
struct OpTimer {
    LatencyRecorder rec;
    size_t   batch;
    uint64_t accum = 0;
    size_t   n = 0;
    OpTimer(size_t cap, size_t b)
        : rec(cap / b + 2, (double)b), batch(b) {}
    inline void add(uint64_t c) {
        if (batch == 1) { rec.record(c); return; }
        accum += c;
        if (++n == batch) { rec.record(accum); accum = 0; n = 0; }
    }
};

void print(const char* label, const Result& r, const Result* base) {
    LatencyRecorder::print(label, r.lat);
    std::printf("      %.2f M cmd/s", r.mops);
    if (base && base->lat.p50 > 0) {
        const double delta = r.lat.p50 - base->lat.p50;
        std::printf("   |   this layer adds %+.1f ns at p50 (%+.0f%%)",
                    delta, 100.0 * delta / base->lat.p50);
    }
    std::printf("\n");
}

}  // namespace

int main(int argc, char** argv) {
    const Args args = parse(argc, argv);
    const size_t batch = suggested_batch();
    const auto work = build_workload(args);

    size_t n_cancels = 0;
    for (const auto& c : work) n_cancels += c.is_cancel;

    std::printf("== pipeline benchmark ==\n");
    std::printf("timer: %s | %.3f ticks/ns | resolution %.2f ns\n",
                timer_name(), cycles_per_ns(), timer_resolution_ns());
    if (timer_is_coarse())
        std::printf("  timing %zu operations per sample (quantization ~%.2f ns)\n",
                    batch, timer_resolution_ns() / batch);
    std::printf("\nworkload: %zu commands, %u sessions, %u levels per side\n",
                work.size(), args.sessions, args.depth);
    std::printf("          %.0f%% cancels, %d%% aggressive\n\n",
                100.0 * n_cancels / work.size(), args.aggressive_pct);

    // Each stage is a lambda so the whole set can be repeated. Running each
    // stage exactly once -- as this benchmark originally did -- cannot resolve
    // a small layer cost: allocator state, cache occupancy and CPU frequency
    // all differ between one stage and the next, and that variance turned out
    // to exceed the effect being measured. The first version reported market
    // data as costing MINUS 30 ns, which is not a result, it is noise wearing
    // a result's clothing.
    auto stage1 = [&]() -> Result {
    Result r1{};
    {
        MatchingEngine e(1u << 21, 1);
        OpTimer t(work.size(), batch);
        // The engine has no id mapping, so client order ids are used directly.
        // That is precisely the limitation the gateway exists to remove.
        const uint64_t w0 = now_cycles();
        for (const auto& c : work) {
            if (c.is_cancel) {
                const uint64_t a = now_cycles();
                e.cancel(c.cancel_target);
                t.add(now_cycles() - a);
            } else {
                NewOrder o;
                o.order_id = c.cl_ord_id; o.price = c.price; o.qty = c.qty;
                o.side = c.side; o.type = c.type;
                const uint64_t a = now_cycles();
                e.submit(o);
                t.add(now_cycles() - a);
            }
            e.clear_output();
        }
        const double secs = cycles_to_ns(now_cycles() - w0) / 1e9;
        r1 = {t.rec.summarize(), work.size() / secs / 1e6, e.exec_count(),
              e.trade_qty(), e.book().live_orders(), 0};
    }
    return r1; };

    auto stage2 = [&]() -> Result {
    Result r2{};
    {
        OrderGateway::Config cfg;
        cfg.max_orders_per_book = 1u << 21;
        cfg.smp = SmpPolicy::None;   // isolate transport cost from SMP policy
        cfg.reserve_orders = args.orders;
        OrderGateway g(cfg);
        for (uint32_t s = 1; s <= args.sessions; ++s) g.open_session(s, 1000 + s);

        OpTimer t(work.size(), batch);
        const uint64_t w0 = now_cycles();
        for (const auto& c : work) {
            if (c.is_cancel) {
                ClientCancel x;
                x.session = c.session; x.cl_ord_id = c.cl_ord_id;
                x.orig_cl_ord_id = c.cancel_target;
                const uint64_t a = now_cycles();
                g.on_cancel(x);
                t.add(now_cycles() - a);
            } else {
                ClientNewOrder o;
                o.session = c.session; o.cl_ord_id = c.cl_ord_id;
                o.price = c.price; o.qty = c.qty; o.side = c.side; o.type = c.type;
                const uint64_t a = now_cycles();
                g.on_new_order(o);
                t.add(now_cycles() - a);
            }
            g.clear_reports();
        }
        const double secs = cycles_to_ns(now_cycles() - w0) / 1e9;
        r2 = {t.rec.summarize(), work.size() / secs / 1e6,
              g.engine().exec_count(), g.engine().trade_qty(),
              g.engine().book().live_orders(), 0};
    }
    return r2; };

    auto stage3 = [&]() -> Result {
    Result r3{};
    {
        OrderGateway::Config cfg;
        cfg.max_orders_per_book = 1u << 21;
        cfg.smp = SmpPolicy::None;
        cfg.reserve_orders = args.orders;
        OrderGateway g(cfg);
        MarketDataFeed f;
        g.attach_feed(&f);
        for (uint32_t s = 1; s <= args.sessions; ++s) g.open_session(s, 1000 + s);

        OpTimer t(work.size(), batch);
        const uint64_t w0 = now_cycles();
        for (const auto& c : work) {
            if (c.is_cancel) {
                ClientCancel x;
                x.session = c.session; x.cl_ord_id = c.cl_ord_id;
                x.orig_cl_ord_id = c.cancel_target;
                const uint64_t a = now_cycles();
                g.on_cancel(x);
                t.add(now_cycles() - a);
            } else {
                ClientNewOrder o;
                o.session = c.session; o.cl_ord_id = c.cl_ord_id;
                o.price = c.price; o.qty = c.qty; o.side = c.side; o.type = c.type;
                const uint64_t a = now_cycles();
                g.on_new_order(o);
                t.add(now_cycles() - a);
            }
            g.clear_reports();
            f.drain();          // a real subscriber consumes; here we discard
        }
        const double secs = cycles_to_ns(now_cycles() - w0) / 1e9;
        r3 = {t.rec.summarize(), work.size() / secs / 1e6,
              g.engine().exec_count(), g.engine().trade_qty(),
              g.engine().book().live_orders(), f.sequence()};
    }
    return r3; };

    bool replica_ok = false;
    auto stage4 = [&]() -> Result {
    Result r4{};
    {
        OrderGateway::Config cfg;
        cfg.max_orders_per_book = 1u << 21;
        cfg.smp = SmpPolicy::None;
        cfg.reserve_orders = args.orders;
        OrderGateway g(cfg);
        MarketDataFeed f;
        BookReplicator sub(1u << 21, 1);
        g.attach_feed(&f);
        for (uint32_t s = 1; s <= args.sessions; ++s) g.open_session(s, 1000 + s);

        OpTimer t(work.size(), batch);
        const uint64_t w0 = now_cycles();
        for (const auto& c : work) {
            const uint64_t a = now_cycles();
            if (c.is_cancel) {
                ClientCancel x;
                x.session = c.session; x.cl_ord_id = c.cl_ord_id;
                x.orig_cl_ord_id = c.cancel_target;
                g.on_cancel(x);
            } else {
                ClientNewOrder o;
                o.session = c.session; o.cl_ord_id = c.cl_ord_id;
                o.price = c.price; o.qty = c.qty; o.side = c.side; o.type = c.type;
                g.on_new_order(o);
            }
            sub.apply_all(f.messages());     // subscriber is inside the timed span
            t.add(now_cycles() - a);
            g.clear_reports();
            f.drain();
        }
        const double secs = cycles_to_ns(now_cycles() - w0) / 1e9;
        r4 = {t.rec.summarize(), work.size() / secs / 1e6,
              g.engine().exec_count(), g.engine().trade_qty(),
              g.engine().book().live_orders(), f.sequence()};
        // The benchmark is only meaningful if the pipeline was actually correct.
        replica_ok = !sub.stale() && sub.gaps() == 0 &&
                     books_agree(g.engine().book(), sub.book(), 0);
    }
    return r4; };

    // Repeat the whole set. Interleaving stages across repetitions means any
    // drift over the run hits every stage roughly equally instead of
    // accumulating against the ones that happen to run last.
    std::vector<std::vector<Result>> runs(4);
    std::printf("running %zu repetitions", args.reps);
    std::fflush(stdout);
    for (size_t rep = 0; rep < args.reps; ++rep) {
        runs[0].push_back(stage1());
        runs[1].push_back(stage2());
        runs[2].push_back(stage3());
        runs[3].push_back(stage4());
        std::printf(".");
        std::fflush(stdout);
    }
    std::printf("\n\n");

    auto median_p50 = [](std::vector<Result> v) {
        std::sort(v.begin(), v.end(),
                  [](const Result& a, const Result& b) { return a.lat.p50 < b.lat.p50; });
        return v[v.size() / 2];
    };
    auto spread = [](const std::vector<Result>& v) {
        double lo = v[0].lat.p50, hi = v[0].lat.p50;
        for (const auto& r : v) { lo = std::min(lo, r.lat.p50); hi = std::max(hi, r.lat.p50); }
        return hi - lo;
    };

    const Result r1 = median_p50(runs[0]);
    const Result r2 = median_p50(runs[1]);
    const Result r3 = median_p50(runs[2]);
    const Result r4 = median_p50(runs[3]);

    // The largest spread across repetitions is the resolution floor: a layer
    // cost smaller than this cannot be distinguished from run-to-run drift, and
    // reporting it as a measurement would be false precision.
    const double noise = std::max(std::max(spread(runs[0]), spread(runs[1])),
                                  std::max(spread(runs[2]), spread(runs[3])));

    std::printf("-- latency per client command (median of %zu runs) --\n", args.reps);
    print("1  engine only", r1, nullptr);
    print("2  + gateway", r2, &r1);
    print("3  + market data", r3, &r2);
    print("4  + subscriber", r4, &r3);

    std::printf("\n  p50 spread across repetitions: %.1f / %.1f / %.1f / %.1f ns\n",
                spread(runs[0]), spread(runs[1]), spread(runs[2]), spread(runs[3]));
    std::printf("  resolution floor: %.1f ns -- smaller differences are noise\n", noise);

    std::printf("\n-- layer costs at p50 --\n");
    auto layer = [&](const char* name, double delta) {
        std::printf("  %-38s %+7.1f ns%s\n", name, delta,
                    (delta > 0 && delta < noise) || (delta < 0)
                        ? "   (below resolution floor -- not resolvable)" : "");
    };
    std::printf("  %-38s %7.1f ns\n", "matching engine", r1.lat.p50);
    layer("gateway (sessions, ids, reports)", r2.lat.p50 - r1.lat.p50);
    layer("market data publish", r3.lat.p50 - r2.lat.p50);
    layer("subscriber rebuild", r4.lat.p50 - r3.lat.p50);
    std::printf("  ------------------------------------\n");
    std::printf("  %-38s %7.1f ns\n", "end to end", r4.lat.p50);

    std::printf("\n-- consistency across stages --\n");
    std::printf("  executions   %llu / %llu / %llu / %llu\n",
                (unsigned long long)r1.executions, (unsigned long long)r2.executions,
                (unsigned long long)r3.executions, (unsigned long long)r4.executions);
    std::printf("  resting      %llu / %llu / %llu / %llu\n",
                (unsigned long long)r1.resting, (unsigned long long)r2.resting,
                (unsigned long long)r3.resting, (unsigned long long)r4.resting);
    std::printf("  md messages  %llu (stages 3 and 4)\n",
                (unsigned long long)r3.md_messages);
    // Stages 2-4 must agree exactly: same workload, same venue behaviour. Stage
    // 1 differs because without the gateway there is no per-session id space,
    // so its cancels and duplicate ids resolve differently.
    const bool consistent = (r2.executions == r3.executions) &&
                            (r3.executions == r4.executions) &&
                            (r2.resting == r3.resting) &&
                            (r3.resting == r4.resting);
    std::printf("  stages 2-4 identical: %s\n", consistent ? "yes" : "NO (bug)");
    std::printf("  subscriber book matches venue: %s\n",
                replica_ok ? "yes" : "NO (bug)");
    std::printf("\n");
    return (consistent && replica_ok) ? 0 : 1;
}
