// spsc_ring.hpp — wait-free single-producer/single-consumer queue.
//
// Two design points that matter more than the lock-free-ness itself:
//
//  1. head_ and tail_ live on separate cache lines. If they share a line, every
//     producer store invalidates the consumer's copy and you eat a coherence
//     miss per operation — you get all the complexity of lock-free code and the
//     throughput of a mutex.
//
//  2. Each side caches its view of the *other* index. The producer only re-reads
//     tail_ when it believes the queue is full. In steady state neither thread
//     touches the other's line at all.
#pragma once

#include <atomic>
#include <cstddef>
#include <new>
#include <type_traits>

namespace md {

inline constexpr size_t kCacheLine = 64;

template <typename T, size_t Capacity>
class SpscRing {
    static_assert((Capacity & (Capacity - 1)) == 0,
                  "Capacity must be a power of two so the mask replaces a div");
    static_assert(std::is_trivially_copyable_v<T>);

public:
    SpscRing() = default;
    SpscRing(const SpscRing&) = delete;
    SpscRing& operator=(const SpscRing&) = delete;

    bool try_push(const T& v) noexcept {
        const size_t h = head_.load(std::memory_order_relaxed);
        if (h - cached_tail_ >= Capacity) {
            cached_tail_ = tail_.load(std::memory_order_acquire);
            if (h - cached_tail_ >= Capacity) return false;  // full
        }
        buf_[h & (Capacity - 1)] = v;
        head_.store(h + 1, std::memory_order_release);
        return true;
    }

    bool try_pop(T& out) noexcept {
        const size_t t = tail_.load(std::memory_order_relaxed);
        if (t == cached_head_) {
            cached_head_ = head_.load(std::memory_order_acquire);
            if (t == cached_head_) return false;  // empty
        }
        out = buf_[t & (Capacity - 1)];
        tail_.store(t + 1, std::memory_order_release);
        return true;
    }

    size_t size() const noexcept {
        return head_.load(std::memory_order_acquire) -
               tail_.load(std::memory_order_acquire);
    }
    static constexpr size_t capacity() { return Capacity; }

private:
    alignas(kCacheLine) std::atomic<size_t> head_{0};
    alignas(kCacheLine) size_t cached_tail_{0};   // producer-private
    alignas(kCacheLine) std::atomic<size_t> tail_{0};
    alignas(kCacheLine) size_t cached_head_{0};   // consumer-private
    alignas(kCacheLine) T buf_[Capacity];
};

}  // namespace md
