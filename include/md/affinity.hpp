// affinity.hpp — keeping the hot threads on the fast cores.
//
// Linux: pin to a specific core with sched_setaffinity. Migration between cores
// means a cold L1/L2 and a fresh set of cache misses, which shows up directly in
// the tail.
//
// macOS: there is no CPU affinity. THREAD_AFFINITY_POLICY exists, is accepted,
// and is ignored on Apple Silicon — the kernel reserves core placement to
// itself. Calling it and reporting success would be a lie.
//
// The control that does exist on Apple Silicon is QoS class, and it matters more
// than pinning would. M-series chips are heterogeneous: performance cores and
// efficiency cores with substantially different clocks and cache. A thread that
// lands on an E-core doesn't get slightly worse latency, it gets a different
// distribution entirely. QOS_CLASS_USER_INTERACTIVE is the strongest hint that
// a thread belongs on a P-core, and it is the difference between a benchmark
// that means something and one that measures which core the scheduler felt like
// using.
//
// Also worth knowing on a laptop: low-power mode parks the P-cores. Check it
// before trusting any number.
#pragma once

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#elif defined(__APPLE__)
#include <pthread.h>
#include <sys/qos.h>
#endif

namespace md {

// Place the calling thread as well as the platform allows. Returns a short
// description of what actually happened, which the benchmark prints — the
// caller should never assume the request succeeded.
inline const char* place_current_thread(int core_hint) {
#if defined(__linux__)
    if (core_hint < 0) return "unpinned";
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core_hint, &set);
    return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0
               ? "pinned to core"
               : "pin failed (permissions or core out of range)";
#elif defined(__APPLE__)
    (void)core_hint;
    if (pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) == 0)
        return "QoS=USER_INTERACTIVE (P-core preferred; no pinning on macOS)";
    return "QoS request failed";
#else
    (void)core_hint;
    return "no thread placement on this platform";
#endif
}

inline bool platform_supports_pinning() {
#if defined(__linux__)
    return true;
#else
    return false;
#endif
}

}  // namespace md
