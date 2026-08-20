# Running on Apple Silicon

Everything builds and runs. Three things behave differently from x86, and one of
them changes how you should read the numbers.

## Quick start

```bash
xcode-select --install     # if you don't have it
bash setup-macos.sh
```

That checks the toolchain, reports your P/E core split, warns about Low Power
Mode and battery, builds, runs the correctness suite, and does a quick
benchmark. Then:

```bash
make run       # full run with the threaded pipeline
make tsan      # race detector over the ring and seqlock
```

## What's different

### Timing: batched, not per-message

There's no `RDTSCP` on ARM. `mach_absolute_time()` reads `CNTVCT_EL0`, which
Apple clocks at 24 MHz — **41.67 ns per tick**. The book applies in about
150 ns, so timing a single operation puts it in one of roughly three buckets and
the resulting percentiles are quantization noise rather than latency.

The PMU cycle counter would solve this and requires entitlements macOS won't
grant an ordinary binary. So instead the harness detects the coarse timer and
times batches of 32 operations, reporting the per-operation mean. Quantization
error drops from 41.7 ns to about 1.3 ns.

What you gain and lose: the median is trustworthy and the A/B comparison against
the `std::map` baseline stays valid, because both implementations are measured
identically. The extreme tail is smoothed — averaging 32 operations hides a
single 30 µs outlier inside a batch. If you need real tail numbers, run it on a
Linux x86 box.

There's a compensation you might not expect. Per-message timing pays two clock
reads per message, and on x86 that instrumentation cost about 58 ns against a
~120 ns signal — roughly a third of what it claimed to measure. Batched timing
removes almost all of that, so the batched median is closer to the true cost
than a per-message median is.

Measured on an M4: book apply lands at 31 ns p50, and the `std::map` baseline at
90 ns, for a 2.8x speedup. Full pipeline tick-to-book p50 is 208 ns.

### Huge pages do nothing, and don't need to

`madvise(MADV_HUGEPAGE)` is Linux-only and compiles out. That optimization was
worth 27% on x86, so it's reasonable to expect a regression. There isn't one.

macOS on Apple Silicon uses **16 KB base pages** rather than x86's 4 KB, and the
M-series L2 TLB holds around 3000 entries. The ~16 MB live-order working set
needs about 1000 mappings instead of 4000, and fits in the TLB without help. The
problem the huge pages were solving doesn't exist on your machine.

The other memory-layout change — collapsing the hash index from two parallel
arrays into one 16-byte entry, halving cache misses per probe — is pure ISA
independence and gives you the same win.

This is worth being able to say out loud in an interview: the optimization was
correct for the platform it was measured on, and knowing *why* it's unnecessary
elsewhere is the actual understanding.

### No core pinning — QoS instead

macOS has no `sched_setaffinity`. `THREAD_AFFINITY_POLICY` exists, is accepted,
and is ignored on Apple Silicon; the kernel keeps core placement to itself.
Calling it and reporting success would be a lie, so `affinity.hpp` doesn't.

What matters more on a heterogeneous chip is *which kind* of core you land on. A
thread that gets scheduled onto an E-core doesn't get slightly worse latency, it
gets a completely different distribution. `QOS_CLASS_USER_INTERACTIVE` is the
strongest available hint that a thread belongs on a P-core, so the hot threads
request it. `--pin` is accepted and ignored; the benchmark prints what actually
happened rather than what you asked for.

## Before you trust any number

- **Plug in.** On battery the SoC clocks down and the numbers move a lot.
- **Low Power Mode off.** It parks the P-cores entirely.
- **Close Chrome.** Seriously — on an 8-core machine, three benchmark threads
  plus a browser means the scheduler is your bottleneck, not the book.
- **Check your P-core count.** `sysctl hw.perflevel0.logicalcpu`. A base M1 has
  4. The pipeline runs three threads, so on a 4 P-core machine you're fine;
  below that, queueing delay measures the scheduler.
- **Run it several times.** Identical code measured 29.9 to 33.9 ns across six
  runs on an M4. One early run had the baseline beating the optimized book at
  p99.9. Report the median of several runs, never a single one.

## Profiling

No `perf`. `make profile` uses `xctrace` to drive the same Time Profiler that
Instruments.app uses, and writes `bench.trace` — open it and you get the
call-tree equivalent of a flamegraph. The inverted call tree is the view you
want for finding hot leaves.

## If the build fails

Apple clang older than Xcode 13 has patchy C++20. Check with `c++ --version`.
Real GCC or upstream LLVM both work:

```bash
brew install llvm
make CXX="$(brew --prefix llvm)/bin/clang++"
```

`-mcpu=native` only works on newer clang; the Makefile probes for it and falls
back to `-mcpu=apple-m1`, which is a safe baseline for M1 through M4. Run
`make info` to see what it picked.
