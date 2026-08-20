// bench_main.cpp — the pipeline, end to end, with numbers attached.
//
//   [feed bytes] --> ingress thread: decode + stamp TSC
//                       |
//                    SPSC ring (lock-free, cache-line separated)
//                       |
//                    book thread: apply to order book, stamp TSC again
//                       |
//                    seqlock<TopOfBook>  --> slow consumer (conflated)
//
// Three things get measured, and keeping them apart is most of the value:
//
//   service time    — pop to book-updated. The engine's own cost.
//   queueing delay  — ingress to pop. Cost of the feed arriving faster than the
//                     book can drain it, or of the OS not scheduling us.
//   tick-to-book    — the sum. What a trading desk actually experiences.
//
// A single "latency" number conflates all three, and then you spend a week
// optimizing a book that was never the bottleneck.

#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "md/affinity.hpp"
#include "md/feed_gen.hpp"
#include "md/latency.hpp"
#include "md/naive_book.hpp"
#include "md/order_book.hpp"
#include "md/protocol.hpp"
#include "md/seqlock.hpp"
#include "md/spsc_ring.hpp"
#include "md/tsc.hpp"

using namespace md;

namespace {

constexpr size_t kRingSize = 1u << 12;  // 64Ki events = 4 MiB

// Spin-wait hint. PAUSE on x86; YIELD on ARM. Without it a spinning thread
// saturates the pipeline and, on SMT, starves its sibling.
inline void cpu_relax() {
#if defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#endif
}

struct Args {
    size_t   messages      = 2'000'000;
    uint16_t symbols       = 4;
    int      producer_core = -1;
    int      consumer_core = -1;
    bool     cdf           = true;
    bool     skip_naive    = false;
    bool     skip_pipeline = false;
    double   rate_mmsg     = 0.0;   // 0 = unpaced firehose
    bool     publish_always = false; // republish even when TOB is unchanged
};

Args parse(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        std::string s = argv[i];
        auto next = [&]() -> std::string { return (i + 1 < argc) ? argv[++i] : ""; };
        if      (s == "--messages")    a.messages = std::stoull(next());
        else if (s == "--symbols")     a.symbols  = (uint16_t)std::stoul(next());
        else if (s == "--pin")         { a.producer_core = std::stoi(next());
                                         a.consumer_core = std::stoi(next()); }
        else if (s == "--no-cdf")      a.cdf = false;
        else if (s == "--no-naive")    a.skip_naive = true;
        else if (s == "--no-pipeline") a.skip_pipeline = true;
        else if (s == "--rate")        a.rate_mmsg = std::stod(next());
        else if (s == "--publish-always") a.publish_always = true;
        else if (s == "--help") {
            std::printf("usage: bench [--messages N] [--symbols N] [--pin P C]\n"
                        "             [--rate M] [--no-cdf] [--no-naive]\n"
                        "             [--no-pipeline]\n\n"
                        "  --rate M   pace the producer at M million msg/s.\n"
                        "             Without it the producer reads from memory\n"
                        "             as fast as it can, the ring saturates, and\n"
                        "             queueing delay measures ring depth divided\n"
                        "             by service rate rather than the engine.\n"
                        "             Set it below your Stage 1 throughput.\n"
                        "  --publish-always\n"
                        "             Store to the seqlock on every message\n"
                        "             instead of only when top-of-book moved.\n"
                        "             The old behaviour; use it to measure what\n"
                        "             the conditional publish is worth.\n");
            std::exit(0);
        }
    }
    return a;
}

// Run one book implementation over the whole feed, timing each apply.
template <typename BookT>
LatencyRecorder::Summary run_single_threaded(const std::vector<uint8_t>& feed,
                                             size_t messages, double& mmsg_s,
                                             uint64_t& unmatched,
                                             size_t batch) {
    BookT book(1u << 20);
    // One sample per batch, reported per-message via the scale factor.
    LatencyRecorder rec(messages / batch + 2, static_cast<double>(batch));
    const uint8_t* p = feed.data();
    size_t left = feed.size();
    Event e{};

    // Warm i-cache and branch predictors so the first samples aren't measuring
    // cold start rather than steady-state cost.
    {
        const uint8_t* wp = p;
        size_t wl = std::min<size_t>(left, 1 << 16);
        Event we{};
        while (wl) { size_t n = decode(wp, wl, we); if (!n) break; wp += n; wl -= n; }
    }

    const uint64_t t0 = now_cycles();
    uint64_t mark = now_cycles();
    size_t in_batch = 0;
    while (left) {
        const size_t n = decode(p, left, e);
        if (!n) break;
        book.apply(e);
        if (++in_batch == batch) {
            const uint64_t end = now_cycles();
            rec.record(end - mark);
            in_batch = 0;
            mark = now_cycles();
        }
        p += n;
        left -= n;
    }
    const uint64_t t1 = now_cycles();
    mmsg_s = messages / (cycles_to_ns(t1 - t0) / 1e9) / 1e6;
    unmatched = book.unmatched();
    return rec.summarize();
}

}  // namespace

int main(int argc, char** argv) {
    const Args args = parse(argc, argv);
    const unsigned cores = std::thread::hardware_concurrency();

    std::printf("== Low-latency market data feed handler & order book ==\n");
    std::printf("timer: %s | %.3f ticks/ns | resolution %.2f ns\n",
                timer_name(), cycles_per_ns(), timer_resolution_ns());
    std::printf("cores %u | pinning %s | Event %zu B, align %zu\n", cores,
                platform_supports_pinning() ? "available" : "unavailable",
                sizeof(Event), alignof(Event));

    const size_t batch = suggested_batch();
    if (timer_is_coarse()) {
        std::printf(
            "\n  note: one timer tick is %.1f ns, too coarse to time a single\n"
            "  book operation (~150 ns). Timing %zu operations per sample and\n"
            "  reporting the per-operation mean, so quantization error is\n"
            "  ~%.2f ns instead of ~%.1f ns. Percentiles below are therefore\n"
            "  over batches of %zu, not individual messages: the median is\n"
            "  trustworthy, the extreme tail is smoothed by averaging.\n",
            timer_resolution_ns(), batch, timer_resolution_ns() / batch,
            timer_resolution_ns(), batch);
    }

    FeedConfig fc;
    fc.messages = args.messages;
    fc.symbols  = args.symbols;
    std::printf("\nGenerating %zu messages across %u symbols...\n", fc.messages,
                fc.symbols);
    const std::vector<uint8_t> feed = generate_feed(fc);
    std::printf("Feed: %.1f MiB, %.1f B/msg\n", feed.size() / 1048576.0,
                (double)feed.size() / (double)fc.messages);

    // ---- Stage 1: textbook book vs optimized book --------------------------
    std::printf("\n-- Stage 1: book apply cost, single thread --\n");
    double mm_naive = 0, mm_fast = 0;
    uint64_t un_naive = 0, un_fast = 0;
    LatencyRecorder::Summary s_naive{};

    if (!args.skip_naive) {
        s_naive = run_single_threaded<NaiveOrderBook>(feed, fc.messages,
                                                      mm_naive, un_naive, batch);
        LatencyRecorder::print("std::map baseline", s_naive);
    }
    auto s_fast = run_single_threaded<OrderBook>(feed, fc.messages, mm_fast,
                                                 un_fast, batch);
    LatencyRecorder::print("bitmap + pool", s_fast);

    if (!args.skip_naive && s_fast.p50 > 0) {
        std::printf("\n  speedup:  p50 %.2fx   p99 %.2fx   p99.9 %.2fx   "
                    "throughput %.2fx\n",
                    s_naive.p50 / s_fast.p50, s_naive.p99 / s_fast.p99,
                    s_naive.p999 / s_fast.p999, mm_fast / mm_naive);
        std::printf("  throughput: %.2f -> %.2f M msg/s\n", mm_naive, mm_fast);
        if (un_naive != un_fast)
            std::printf("  !! implementations disagree on stale refs (%llu vs "
                        "%llu) -- not equivalent\n",
                        (unsigned long long)un_naive, (unsigned long long)un_fast);
        else
            std::printf("  both implementations agree: %llu stale references\n",
                        (unsigned long long)un_fast);
    } else {
        std::printf("  throughput: %.2f M msg/s\n", mm_fast);
    }

    if (args.skip_pipeline) { std::printf("\n"); return 0; }

    // ---- Stage 2: full pipeline -------------------------------------------
    if (cores < 3) {
        std::printf("\n  !! Only %u core(s) visible. Producer, book thread and\n"
                    "     consumer must time-slice one CPU, so queueing delay\n"
                    "     below measures the scheduler, not the engine. Service\n"
                    "     time remains meaningful; tick-to-book does not. For a\n"
                    "     real number use >=3 cores with --pin.\n", cores);
    }

    std::printf("\n  thread placement: %s\n",
                place_current_thread(args.producer_core));

    OrderBook book(1u << 20);
    auto ring = std::make_unique<SpscRing<Event, kRingSize>>();
    Seqlock<TopOfBook> tob;
    LatencyRecorder tick_to_book(fc.messages);
    // Service time is the only pipeline metric small enough to be swamped by a
    // coarse timer, so it batches like Stage 1 does. Queueing and tick-to-book
    // are microseconds or worse; one 41.67 ns tick is noise against those.
    LatencyRecorder service_time(fc.messages / batch + 2,
                                 static_cast<double>(batch));
    LatencyRecorder queue_delay(fc.messages);

    std::atomic<bool> producer_done{false};
    std::atomic<bool> shutdown{false};
    std::atomic<uint64_t> backpressure{0};
    std::atomic<uint64_t> consumer_reads{0};
    std::atomic<uint64_t> consumer_torn{0};
    std::atomic<uint64_t> conflated{0};
    std::atomic<uint64_t> ring_high_water{0};
    std::atomic<uint64_t> publishes{0};
    std::atomic<uint64_t> publishes_skipped{0};

    // Slow consumer: 500us between reads, ~1000x slower than the feed. It must
    // not appear anywhere in the book thread's latency numbers.
    std::thread slow_consumer([&] {
        uint64_t last_seq = 0;
        TopOfBook t{};
        while (!shutdown.load(std::memory_order_relaxed)) {
            if (tob.try_load(t)) {
                consumer_reads.fetch_add(1, std::memory_order_relaxed);
                if (t.seq > last_seq) {
                    conflated.fetch_add(t.seq - last_seq - 1,
                                        std::memory_order_relaxed);
                    last_seq = t.seq;
                }
            } else {
                consumer_torn.fetch_add(1, std::memory_order_relaxed);
            }
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
    });

    const uint64_t wall0 = now_cycles();

    std::thread ingress([&] {
        const char* placed = place_current_thread(args.producer_core);
        (void)placed;
        const uint8_t* p = feed.data();
        size_t left = feed.size();
        Event e{};
        uint64_t spins = 0, sent = 0;
        // Cycles per message implied by the requested rate. A real feed is
        // paced by the exchange and the network; a producer reading from RAM is
        // not, and an unpaced producer measures your ring size, not your engine.
        const double cyc_per_msg =
            args.rate_mmsg > 0.0
                ? cycles_per_ns() * 1000.0 / args.rate_mmsg
                : 0.0;
        const uint64_t pace_origin = now_cycles();
        while (left) {
            const size_t n = decode(p, left, e);
            if (!n) break;
            if (cyc_per_msg > 0.0) {
                const uint64_t due =
                    pace_origin + static_cast<uint64_t>(cyc_per_msg * sent);
                while (now_cycles() < due) cpu_relax();
            }
            ++sent;
            e.ingress = now_cycles();  // the "tick"
            int local = 0;
            while (!ring->try_push(e)) {
                cpu_relax();
                ++spins;
                if (++local > 1024) { std::this_thread::yield(); local = 0; }
            }
            p += n;
            left -= n;
        }
        backpressure.store(spins, std::memory_order_relaxed);
        producer_done.store(true, std::memory_order_release);
    });

    std::thread book_thread([&] {
        const char* placed = place_current_thread(args.consumer_core);
        (void)placed;
        Event e{};
        uint64_t seq = 0, hw = 0, since_sample = 0, in_batch = 0;
        uint64_t svc_accum = 0, pub = 0, skipped = 0;
        // Sentinel that can't equal a real epoch, so the first message for each
        // symbol always publishes.
        uint64_t last_epoch[kMaxSymbols];
        for (auto& v : last_epoch) v = UINT64_MAX;
        for (;;) {
            // ring->size() reads the producer's atomic. Calling it every
            // iteration drags that cache line across cores on every message and
            // defeats the whole cached-index design, costing ~2x throughput.
            // Sample it rarely instead; a high-water mark doesn't need to be
            // exact.
            if (++since_sample >= 8192) {
                since_sample = 0;
                const size_t depth = ring->size();
                if (depth > hw) hw = depth;
            }
            if (ring->try_pop(e)) {
                const uint64_t popped = now_cycles();
                book.apply(e);
                const uint64_t done = now_cycles();

                queue_delay.record(popped - e.ingress);
                tick_to_book.record(done - e.ingress);
                if (batch == 1) {
                    service_time.record(done - popped);
                } else {
                    // Sum the pop->applied intervals only. Timing the wall span
                    // across a batch instead would include the consumer idling
                    // between arrivals, and the result would be the message
                    // arrival interval -- i.e. throughput -- wearing service
                    // time's label.
                    //
                    // Summing individually-quantized intervals still averages
                    // correctly: each read rounds to a whole tick independently
                    // of the work being measured, so the rounding behaves like
                    // dither and cancels over the batch rather than biasing it.
                    svc_accum += done - popped;
                    if (++in_batch == batch) {
                        service_time.record(svc_accum);
                        svc_accum = 0;
                        in_batch = 0;
                    }
                }

                // Conflated publish: overwrite state, never enqueue. A reader
                // that falls behind loses history, not the writer's time.
                //
                // Most messages are adds and cancels deep in the book that
                // leave the best bid and ask untouched, so republishing on
                // every message re-broadcasts identical state. Comparing first
                // costs a few register compares; the store costs two fences.
                // The epoch is a plain counter the book bumps only when the
                // touch price or the size at the touch actually moved. Testing
                // it first means a deep-book add or cancel costs one integer
                // compare -- we never call top(), which would otherwise do two
                // bitmap lookups and two random reads into a 1.5 MiB array on
                // every message just to discover nothing changed.
                const uint64_t ep = book.tob_epoch(e.symbol);
                if (ep != last_epoch[e.symbol] || args.publish_always) {
                    last_epoch[e.symbol] = ep;
                    TopOfBook t = book.top(e.symbol);
                    t.seq     = ++seq;
                    t.exch_ts = e.exch_ts;
                    tob.store(t);
                    ++pub;
                } else {
                    ++skipped;
                }
            } else if (producer_done.load(std::memory_order_acquire) &&
                       ring->size() == 0) {
                break;
            } else {
                cpu_relax();
            }
        }
        ring_high_water.store(hw, std::memory_order_relaxed);
        publishes.store(pub, std::memory_order_relaxed);
        publishes_skipped.store(skipped, std::memory_order_relaxed);
    });

    ingress.join();
    book_thread.join();
    const uint64_t wall1 = now_cycles();
    shutdown.store(true);
    slow_consumer.join();

    const double secs = cycles_to_ns(wall1 - wall0) / 1e9;

    std::printf("\n-- Stage 2: full pipeline --\n");
    LatencyRecorder::print("service (pop->applied)", service_time.summarize());
    LatencyRecorder::print("queueing (in->pop)", queue_delay.summarize());
    LatencyRecorder::print("tick-to-book (total)", tick_to_book.summarize());
    std::printf("\n  throughput:   %.2f M msg/s over %.3f s\n",
                fc.messages / secs / 1e6, secs);
    if (args.rate_mmsg > 0.0)
        std::printf("  producer:     paced at %.2f M msg/s\n", args.rate_mmsg);
    else
        std::printf("  producer:     UNPACED -- ring saturates, so queueing\n"
                    "                below is ring-depth/service-rate, not the\n"
                    "                engine. Re-run with --rate to fix.\n");
    std::printf("  ring:         %zu slots (%.1f MiB), high water %llu (%.1f%% full)\n",
                kRingSize, kRingSize * sizeof(Event) / 1048576.0,
                (unsigned long long)ring_high_water.load(),
                100.0 * ring_high_water.load() / kRingSize);
    std::printf("  backpressure: %llu producer pause-spins\n",
                (unsigned long long)backpressure.load());

    std::printf("\n-- Stage 3: slow-consumer isolation --\n");
    std::printf("  consumer reads %llu, torn reads retried %llu\n",
                (unsigned long long)consumer_reads.load(),
                (unsigned long long)consumer_torn.load());
    std::printf("  states conflated away: %llu (%.2f%% of updates)\n",
                (unsigned long long)conflated.load(),
                100.0 * conflated.load() / (double)(fc.messages ? fc.messages : 1));
    std::printf("  consumer skipped stale state instead of applying\n"
                "  backpressure; book-thread blocking time on it: 0 ns\n");
    {
        const uint64_t pub = publishes.load(), skip = publishes_skipped.load();
        const uint64_t tot = pub + skip;
        std::printf("\n  top-of-book publishes: %llu of %llu messages (%.1f%%)\n",
                    (unsigned long long)pub, (unsigned long long)tot,
                    tot ? 100.0 * pub / tot : 0.0);
        if (args.publish_always)
            std::printf("  --publish-always set: storing unconditionally\n");
        else
            std::printf("  %llu stores skipped because top of book had not moved\n",
                        (unsigned long long)skip);
    }

    std::printf("\n-- Book integrity --\n");
    std::printf("  applied %llu | live %llu | stale refs %llu | pool drops %llu\n",
                (unsigned long long)book.applied(),
                (unsigned long long)book.live_orders(),
                (unsigned long long)book.unmatched(),
                (unsigned long long)book.dropped());
    bool any_crossed = false;
    for (uint16_t sy = 0; sy < fc.symbols; ++sy) {
        const int32_t b = book.best_bid(sy), a = book.best_ask(sy);
        any_crossed |= book.crossed(sy);
        std::printf("  sym %u:  bid %6d x %-8llu   ask %6d x %-8llu   spread %d\n",
                    sy, b, (unsigned long long)(b >= 0 ? book.qty_at(sy, 'B', b) : 0),
                    a, (unsigned long long)(a >= 0 ? book.qty_at(sy, 'S', a) : 0),
                    (b >= 0 && a >= 0) ? a - b : -1);
    }
    std::printf("  invariant (bid < ask, every symbol): %s\n",
                any_crossed ? "VIOLATED" : "held");

    if (args.cdf) {
        service_time.print_cdf("service time");
        tick_to_book.print_cdf("tick-to-book");
    }
    std::printf("\n");
    return 0;
}
