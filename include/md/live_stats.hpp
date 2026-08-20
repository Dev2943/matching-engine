// live_stats.hpp — telemetry the hot path can afford.
//
// A dashboard needs percentiles continuously, not at the end of a run. Storing
// every sample the way the benchmark does would grow without bound in a process
// meant to run for days, and sorting to get a median is not something the book
// thread can do between messages.
//
// So: a log-linear histogram, HdrHistogram's idea at a fraction of the code.
// Recording is a CLZ, a shift, and an increment — a handful of cycles into a
// 256-byte array that never leaves L1. Percentiles are computed later by
// whoever asks, off the hot path.
//
// Buckets are 16 octaves x 4 linear sub-buckets, so resolution is always within
// 25% of the value being measured: fine near 20 ns where our numbers live,
// coarse at 60 us where we only care that an outlier happened.
#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>

namespace md {

// 20 octaves x 4 sub-buckets. Tops out near 1.8 ms, comfortably above the
// worst scheduling outliers observed (~160 us), so the last bucket stays an
// overflow indicator rather than a place percentiles go to die.
inline constexpr uint32_t kHistBuckets = 80;

struct LatencyHistogram {
    uint32_t bucket[kHistBuckets];
    uint64_t count;
    uint64_t sum_ns;
    uint64_t max_ns;

    void clear() { std::memset(this, 0, sizeof(*this)); }

    static uint32_t index_for(uint64_t ns) {
        if (ns < 4) return static_cast<uint32_t>(ns);
        const uint32_t octave = 63u - __builtin_clzll(ns);      // floor(log2)
        const uint32_t sub    = static_cast<uint32_t>((ns >> (octave - 2)) & 3);
        const uint32_t idx    = (octave - 1) * 4 + sub;
        return idx < kHistBuckets ? idx : kHistBuckets - 1;
    }

    // Lower edge of a bucket, for turning counts back into nanoseconds.
    static uint64_t value_for(uint32_t idx) {
        if (idx < 4) return idx;
        const uint32_t octave = idx / 4 + 1;
        const uint32_t sub    = idx % 4;
        return (uint64_t(4 + sub) << (octave - 2));
    }

    inline void record(uint64_t ns) {
        ++bucket[index_for(ns)];
        ++count;
        sum_ns += ns;
        if (ns > max_ns) max_ns = ns;
    }

    // Linear scan of the buckets. Only the reporting thread runs this.
    uint64_t percentile(double p) const {
        if (count == 0) return 0;
        // Round UP, and never below 1. floor(p * count) is zero whenever
        // count < 1/p -- so p99 over 50 samples targeted rank 0 and returned
        // the first bucket, which is 0 ns. The failure is silent and looks
        // like a fast tail rather than a broken calculation: p50 read 0 ns
        // beside a mean of 1431 ns.
        uint64_t target = static_cast<uint64_t>(p * static_cast<double>(count) + 0.999999);
        if (target == 0) target = 1;
        if (target > count) target = count;
        uint64_t seen = 0;
        for (uint32_t i = 0; i < kHistBuckets; ++i) {
            seen += bucket[i];
            if (seen >= target) return value_for(i);
        }
        return max_ns;
    }
    double mean() const {
        return count ? static_cast<double>(sum_ns) / count : 0.0;
    }
};

// Everything the dashboard shows, in one trivially-copyable blob so it can ride
// through a seqlock in a single publish.
struct EngineStats {
    uint64_t seq;
    uint64_t applied;          // messages into the book, cumulative
    uint64_t publishes;        // top-of-book stores actually performed
    uint64_t suppressed;       // stores skipped: top hadn't moved
    uint64_t live_orders;
    uint64_t stale_refs;
    uint64_t session;          // feed replays completed
    uint32_t ring_depth;
    uint32_t ring_capacity;
    uint64_t backpressure;        // cumulative producer spins since start
    // Spins during the last window only. The cumulative figure is dominated by
    // startup -- while the book faults in its level arrays and fills to its
    // resting population, the ring genuinely does back up -- and it never falls
    // again, so reporting it as a live condition claims a problem that ended
    // seconds after launch.
    uint64_t backpressure_window;
    double   msgs_per_sec;     // instantaneous, over the last window
    double   window_s;         // duration the histograms below cover
    // Both cover the last window only, not all of history.
    LatencyHistogram service;  // pop -> book updated
    LatencyHistogram tick_to_book;
};

}  // namespace md
