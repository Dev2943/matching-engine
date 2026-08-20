// seqlock.hpp — how a slow consumer stops being the feed's problem.
//
// The requirement "one slow consumer never stalls the feed" rules out a queue:
// a bounded queue backpressures the writer, an unbounded one grows until the
// process dies. For *state* rather than *events*, the right answer is conflation
// — a reader that falls behind should skip straight to the current top of book,
// not replay history it no longer cares about.
//
// A seqlock gives that: the writer never blocks and never waits on a reader.
// Readers detect a torn read via the sequence number and retry. Writer cost is
// two atomic increments; reader cost is two loads and a compare.
#pragma once

#include <atomic>
#include <cstdint>
#include <type_traits>

namespace md {

template <typename T>
class Seqlock {
    static_assert(std::is_trivially_copyable_v<T>);

public:
    // Single writer only. Odd sequence => write in progress.
    void store(const T& v) noexcept {
        const uint64_t s = seq_.load(std::memory_order_relaxed);
        seq_.store(s + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        value_ = v;
        std::atomic_thread_fence(std::memory_order_release);
        seq_.store(s + 2, std::memory_order_relaxed);
    }

    // Any number of readers. False means we raced the writer — call again.
    bool try_load(T& out) const noexcept {
        const uint64_t s0 = seq_.load(std::memory_order_acquire);
        if (s0 & 1u) return false;
        out = value_;
        std::atomic_thread_fence(std::memory_order_acquire);
        return seq_.load(std::memory_order_relaxed) == s0;
    }

    T load() const noexcept {
        T out;
        while (!try_load(out)) {}
        return out;
    }

    uint64_t version() const noexcept {
        return seq_.load(std::memory_order_acquire);
    }

private:
    alignas(64) std::atomic<uint64_t> seq_{0};
    alignas(64) T value_{};
};

}  // namespace md
