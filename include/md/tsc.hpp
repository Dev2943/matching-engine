// tsc.hpp — the cheapest usable clock on each platform, and an honest report of
// how coarse it is.
//
// Measurement overhead and measurement *resolution* are different problems and
// both bite here.
//
//   x86_64        RDTSCP, ~8-10 cycles, 1-cycle resolution (~0.36 ns @ 2.8 GHz).
//                 Fine for timing individual sub-microsecond operations.
//
//   Apple Silicon mach_absolute_time() reads CNTVCT_EL0, which Apple clocks at
//                 24 MHz. That is 41.67 ns per tick. The book applies in ~141 ns,
//                 so a single timed operation lands in one of about three
//                 buckets and the resulting "percentiles" are quantization
//                 noise, not latency. The PMU cycle counter would solve this but
//                 requires entitlements macOS won't grant an ordinary binary.
//                 The fix is to time batches — see timer_is_coarse().
//
//   generic ARM64 CNTVCT_EL0 directly, frequency from CNTFRQ_EL0.
//
// Anything that reports latency must call timer_resolution_ns() and say so,
// rather than printing four significant figures it hasn't earned.
#pragma once

#include <chrono>
#include <cstdint>
#include <thread>

#if defined(__x86_64__) || defined(_M_X64)
#include <x86intrin.h>
#define MD_TIMER_TSC 1
#elif defined(__APPLE__) && defined(__aarch64__)
#include <mach/mach_time.h>
#define MD_TIMER_MACH 1
#elif defined(__aarch64__)
#define MD_TIMER_CNTVCT 1
#endif

namespace md {

// Monotonic tick counter. Units are platform-specific; convert with
// cycles_to_ns(). Serializing enough that it doesn't get hoisted out of the
// region being measured.
inline uint64_t now_cycles() noexcept {
#if defined(MD_TIMER_TSC)
    unsigned aux;
    return __rdtscp(&aux);  // waits for prior loads/stores to retire
#elif defined(MD_TIMER_MACH)
    return mach_absolute_time();
#elif defined(MD_TIMER_CNTVCT)
    uint64_t v;
    // ISB prevents the counter read being reordered ahead of the work.
    asm volatile("isb; mrs %0, cntvct_el0" : "=r"(v)::"memory");
    return v;
#else
    return static_cast<uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

// Ticks per nanosecond.
inline double cycles_per_ns() {
    static const double v = [] {
#if defined(MD_TIMER_MACH)
        // Exact, from the kernel. No calibration loop needed or wanted.
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        // ns = ticks * numer / denom, so ticks/ns = denom / numer.
        return static_cast<double>(tb.denom) / static_cast<double>(tb.numer);
#elif defined(MD_TIMER_CNTVCT)
        uint64_t f;
        asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
        return static_cast<double>(f) / 1e9;
#elif defined(MD_TIMER_TSC)
        using clk = std::chrono::steady_clock;
        const auto t0 = clk::now();
        const uint64_t c0 = now_cycles();
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        const uint64_t c1 = now_cycles();
        const auto t1 = clk::now();
        const double ns =
            std::chrono::duration<double, std::nano>(t1 - t0).count();
        return static_cast<double>(c1 - c0) / ns;
#else
        return 1.0;  // steady_clock already counts ns
#endif
    }();
    return v;
}

inline double cycles_to_ns(uint64_t cycles) {
    return static_cast<double>(cycles) / cycles_per_ns();
}

// Nanoseconds per tick — the granularity of any single measurement.
inline double timer_resolution_ns() { return 1.0 / cycles_per_ns(); }

// True when one tick is too coarse to time a single book operation, so callers
// must batch. The threshold is deliberately conservative: at 5 ns/tick a 141 ns
// operation still resolves into ~28 buckets, which is enough for percentiles.
inline bool timer_is_coarse() { return timer_resolution_ns() > 5.0; }

// How many operations to time as a group so quantization error falls under ~2%.
inline size_t suggested_batch() {
    if (!timer_is_coarse()) return 1;
    const double r = timer_resolution_ns();
    size_t b = 1;
    while (b < 4096 && r / static_cast<double>(b) > 2.0) b *= 2;
    return b;
}

inline const char* timer_name() {
#if defined(MD_TIMER_TSC)
    return "x86 RDTSCP";
#elif defined(MD_TIMER_MACH)
    return "mach_absolute_time (CNTVCT_EL0)";
#elif defined(MD_TIMER_CNTVCT)
    return "CNTVCT_EL0";
#else
    return "steady_clock";
#endif
}

}  // namespace md
