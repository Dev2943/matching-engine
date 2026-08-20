// latency.hpp — measure the tail, not the mean.
//
// A mean latency number is close to useless for trading infrastructure: the
// mean tells you about the fast path you already knew was fast, while the money
// is lost in p99.9. So we record every sample and compute exact percentiles
// offline, rather than bucketing and interpolating.
//
// Recording must not perturb what it measures. record() is one store into a
// pre-reserved, pre-faulted buffer — no allocation, no branch on capacity
// beyond a compare, no syscall.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "md/tsc.hpp"

namespace md {

class LatencyRecorder {
public:
    // `scale` divides every sample before reporting. On a platform whose timer
    // is too coarse to time one operation, the caller times a batch of N and
    // passes scale = N, so the reported unit is still per-operation.
    explicit LatencyRecorder(size_t capacity, double scale = 1.0)
        : scale_(scale > 0 ? scale : 1.0) {
        samples_.reserve(capacity);
        // Touch every page now so the first million records don't take page
        // faults that would show up as fake tail latency.
        samples_.resize(capacity, 0);
        samples_.clear();
    }

    inline void record(uint64_t cycles) noexcept {
        if (samples_.size() < samples_.capacity()) samples_.push_back(cycles);
    }

    size_t count() const noexcept { return samples_.size(); }

    struct Summary {
        double   p50, p90, p99, p999, p9999, max, mean;
        uint64_t n;
    };

    Summary summarize() {
        Summary s{};
        if (samples_.empty()) return s;
        std::sort(samples_.begin(), samples_.end());
        const double cpns = cycles_per_ns() * scale_;
        auto pct = [&](double p) {
            size_t i = static_cast<size_t>(p * (samples_.size() - 1));
            return samples_[i] / cpns;
        };
        long double sum = 0;
        for (uint64_t v : samples_) sum += v;
        s.n     = static_cast<uint64_t>(samples_.size() * scale_);
        s.p50   = pct(0.50);
        s.p90   = pct(0.90);
        s.p99   = pct(0.99);
        s.p999  = pct(0.999);
        s.p9999 = pct(0.9999);
        s.max   = samples_.back() / cpns;
        s.mean  = static_cast<double>(sum / samples_.size()) / cpns;
        return s;
    }

    static void print(const std::string& label, const Summary& s) {
        std::printf("  %-22s n=%-9llu  mean %7.1f  p50 %7.1f  p90 %7.1f  "
                    "p99 %7.1f  p99.9 %8.1f  p99.99 %8.1f  max %9.1f  [ns]\n",
                    label.c_str(), (unsigned long long)s.n, s.mean, s.p50,
                    s.p90, s.p99, s.p999, s.p9999, s.max);
    }

    // ASCII CDF — a percentile table hides bimodality; a curve doesn't.
    void print_cdf(const std::string& label) {
        if (samples_.empty()) return;
        std::sort(samples_.begin(), samples_.end());
        const double cpns = cycles_per_ns() * scale_;
        std::printf("\n  %s — latency distribution\n", label.c_str());
        const double pts[] = {0.0, 0.25, 0.50, 0.75, 0.90, 0.95,
                              0.99, 0.999, 0.9999, 1.0};
        const double hi = samples_.back() / cpns;
        for (double p : pts) {
            size_t i = static_cast<size_t>(p * (samples_.size() - 1));
            double v = samples_[i] / cpns;
            int bars = hi > 0 ? static_cast<int>(48.0 * v / hi) : 0;
            std::printf("   %8.4f%%  %9.1f ns  %s\n", p * 100.0, v,
                        std::string(bars > 0 ? bars : 1, '#').c_str());
        }
    }

    double scale() const noexcept { return scale_; }

private:
    std::vector<uint64_t> samples_;
    double                scale_ = 1.0;
};

}  // namespace md
