# Electronic Exchange Simulator & Low-Latency Trading System

**Live demo: [matching-engine-tau-neon.vercel.app](https://matching-engine-tau-neon.vercel.app/)**: the real C++ engine compiled to WebAssembly, running in your browser: trade against a live order book and walk through price-time priority.

A matching engine, order gateway, market data feed and trading terminal in
C++20. Client orders arrive, cross against resting liquidity under strict
price-time priority, and produce executions and a public feed that a separate
book handler rebuilds exactly.

**Try it in a browser:** [matching-engine-tau-neon.vercel.app](https://matching-engine-tau-neon.vercel.app/). The `site/` folder is an interactive explainer that runs
this engine, compiled to WebAssembly, directly on the page: a live order book you
can trade against, a six-step walkthrough of price-time priority, the feed and
replica check, and a speed test.

Every number below was measured on the machine named beside it. Nothing here is
estimated, and where a measurement could not resolve an effect, it says so.

```
 TRADING TERMINAL                          browser, WebSocket
        │
        ▼
 ORDER GATEWAY          sessions · (session, cl_ord_id) → exchange id ·
        │               validation · ownership · execution reports
        ▼
 MATCHING ENGINE        price-time priority · limit / market / IOC ·
        │               self-match prevention · trade generation
        ▼
 LIMIT ORDER BOOK       O(1) add / cancel / match, allocation-free
        │
        ├──▶ EXECUTION REPORTS ──▶ the one client that owns the order
        └──▶ MARKET DATA FEED  ──▶ every subscriber, sequenced, gap-detectable
                    │
                    ▼
             BOOK REPLICATOR    rebuilds the venue's book from the feed alone
```

## Two systems, deliberately separate

The repository does two different things, and the distinction is the point.

**Feed handler.** Consumes market data from a venue we do not operate. Somebody
else's matching engine decided a trade happened; we replay their add / cancel /
execute stream and reconstruct their book. Executions are *input*.

**Matching engine.** Operates a venue. Orders arrive and we decide what crosses
against what, emitting the executions and book updates a feed handler would
consume. Executions are *output*.

They share the order book and nothing else. The matching engine reaches it only
through its public surface, which is why the feed handler's test count and
benchmarks are unchanged from before the engine existed. And the venue emits a
feed the handler can rebuild — proven below.

## Measured results

Apple M4 (4 performance / 6 efficiency cores), Apple clang 17,
`-O3 -mcpu=native`. Nanoseconds.

### Matching engine

| operation | p50 | p99 |
|---|---|---|
| add (rests) | 63.8 | 89.8 |
| cancel | 63.8 | 89.8 |
| match, 1 level | 37.8 | 70.3 |
| match, 3 levels | 76.8 | 152.3 |
| match, 10 levels | 177.1 | 237.0 |

**14.81 M orders/s** on a mixed stream (80% passive, 12% aggressive, 20%
cancel). `make bench-match`.

A one-level match is *faster* than an add, which looks backwards until you see
why: an aggressive order that fills completely never rests, so it skips the pool
allocation, the index insert and the bitmap set. Resting is the expensive path.
Marginal cost per additional fill is about 11 ns — the level walk is nearly
free, because emptying a level clears its bitmap bit and the next best price is
already there.

### Full pipeline

Median of 5 runs, 300,000 commands each. `make bench-pipeline`.

| stage | p50 | this layer adds |
|---|---|---|
| matching engine alone | 49.5 | — |
| + order gateway | 158.9 | +109.4 |
| + market data feed | 164.1 | +5.2 *(below resolution floor)* |
| + subscriber rebuilding the book | 234.4 | +70.3 |

**Resolution floor: 31.2 ns.** That is the largest p50 spread across
repetitions, and the benchmark refuses to quote a layer cost smaller than it.
Market data publication is genuinely unresolvable at this sample size — it also
showed no throughput difference (5.99 vs 5.79 M cmd/s), so two independent
measures agree that a full order-by-order feed is close to free.

The gateway is the expensive layer, tripling the cost of a command. That is
where identity, validation and reporting live, and it is measured rather than
assumed.

### Feed handler

| | |
|---|---|
| tick-to-book p50 | 160 ns |
| book apply p50 | 112 ns |
| sustained | 4.00 M msg/s |
| stale references | 0 across 652 M messages |
| publish suppression | 99.93% |

`make bench` compares against a `std::map` baseline that is not a straw man: it
uses ordered prices, a hash map for id lookup, and a stored list iterator so
unlinking is O(1) — identical asymptotics. It loses on cache behaviour alone.

### Market simulation

| setting | achieved | accuracy |
|---|---|---|
| 1K | 988/s | 98.8% |
| 10K | 9,880/s | 98.8% |
| 100K | 98,893/s | 98.9% |
| MAX | 790,385/s *(container, single core)* | — |

At the 100K setting, gateway command latency held at **101 ns mean, 112 ns
median, 160 ns p95 and p99** — sustained six-figure throughput with a tail that
barely leaves the median. Book uncrossed at every rate.

The 1.1% shortfall is deliberate. After a scheduling stall the pacer drops the
messages it missed rather than sprinting to restore the average, because
bursting to catch up floods the ring and every message in the burst inherits the
drain time. That trade cost half a percent of throughput and removed a 90x
inflation of tail latency.

## Correctness

**762,693 assertions, zero failures.** `make test`.

| suite | checks |
|---|---|
| feed handler | 376,315 |
| matching engine | 120,156 |
| order gateway | 265,674 |
| market data | 548 |

Matching is tested against exact resulting book state, not plausibility:
execution at the maker's price, partial fills on both sides, FIFO within a
level, multi-level sweeps, sweeps halting at the limit, market orders ignoring
price entirely, IOC discarding its remainder, replaces forfeiting time priority,
and every self-match prevention policy including the case where an order that
*rested* must still carry its owner.

The strongest single test is in market data: run 40,001 client commands through
the gateway, replay the resulting 43,225 feed messages into a **second order
book**, and assert the two are identical — same touch, same quantity and order
count at every level, and the same queue order within each level. Compared at
160 points during the run, not just at the end. Replica 6,292 orders, venue
6,292.

## Design decisions

**Integer tick prices.** No floating point anywhere in the matching path.
Prices are array indices, comparison is exact, and there is no rounding to
reason about.

**Best bid/ask without touching memory.** A three-level bitmap over dense price
ticks (1024 → 16 → 1 words) makes the best price three dependent loads and three
`CLZ` instructions. On top of that it is cached as a plain `int32_t` maintained
incrementally by the mutators, so the common read costs nothing at all. An
`std::map` would be a pointer chase through a red-black tree on the hottest read
in the system.

**Order is exactly 32 bytes**, two per cache line, pinned by a `static_assert`.
Self-match prevention needed an owning account; the fields totalled 28 bytes and
the struct was already padded to 32, so the account went into padding that
existed anyway. A side array would have cost an extra cache line per fill.

**Open addressing with backward-shift deletion** for order id lookup. Add/cancel
churn means erasing about as often as inserting, forever — tombstones would
degrade the table without bound.

**Single writer.** One thread owns the book. Not a concession to simplicity:
matching must be deterministic and replayable, and deterministic ownership is
what buys that. Parallelism, if it ever arrives, belongs across instruments.

**Exchange-assigned order ids.** Clients choose their own, so two clients will
eventually both send id 1. Keying on `(session, cl_ord_id)` and assigning the id
that appears in market data is why FIX distinguishes ClOrdID from OrderID.

**Order-by-order market data**, not aggregated depth. A subscriber rebuilds
queue position, which aggregated depth discards. Private order-entry events stay
off the public feed: a subscriber seeing gaps in a sequence that was never lossy
is worse than useless. A dropped message makes the replica **stale, not wrong** —
it refuses further increments until a snapshot arrives, because a book that is
silently one order off has no way to discover it.

## What didn't work

Five optimisations and two conclusions that measured as nothing. Recorded
because a list of only successes says nothing about whether the author can tell
the difference.

**Huge pages — worked on x86, irrelevant on ARM.** Backing the order pool and
hash table with 2 MiB pages cut random-touch cost 24.8 → 18.2 ns on x86, a 27%
win against a ~1500-entry TLB. On Apple Silicon it does nothing: 16 KB base
pages and a much larger TLB mean the problem does not exist. The `madvise` call
is Linux-only and compiles out.

**Conditional publish — no latency change, large delivery change.** Skipping
99.7% of top-of-book stores did not move service time measurably; an uncontended
cache line is nearly free to write. But the slow consumer went from missing
99.99% of states to missing 0.28%, and torn reads dropped from 35 to under 2.
Same data, 342x fewer stores. A correctness-of-delivery win, not a speed win.

**Ring size — rejected.** Service time is 1.7x higher inside the pipeline than
single-threaded, and a 4 MiB ring looked like a plausible cache polluter.
Shrinking it 16x moved p50 by 2.6 ns, inside the noise floor.

**Cache pollution generally — rejected by the data.** If the producer were
evicting the consumer's working set, the gap should widen with feed size. It
narrows: 2.30x at 200K messages, 1.61x at 2M. The column that moves is the
baseline, not the pipeline. The prediction was backwards.

**Gateway rehashing — the one that worked.** Two `unordered_map`s grew without
bound on the order-entry path, rehashing every element on each doubling.
Pre-sizing them:

| | before | after |
|---|---|---|
| p99.99 | 41,576 ns | **1,266 ns** |
| max | 113,035 ns | **1,441 ns** |

78x on the worst case, and p50 unchanged — reserving fixes the tail, not the
median, exactly as predicted.

## When the instrument lied

Five bugs where the measurement was wrong rather than the system. Each produced
plausible output and passed every test.

**A pacer that burst to catch up.** After a scheduling stall the producer
sprinted to restore its average rate, flooding the ring so every message in the
burst inherited the drain time. Tick-to-book p50 swung between 224 ns and 1.84
ms frame to frame while service time never moved. The tell was the histogram
shape: flat across three decades, which is what a draining queue looks like, not
a latency distribution.

**A percentile function returning zero.** Rank was computed as
`floor(p × count)`, which is zero whenever `count < 1/p` — so p99 read 0 ns for
any sample under 101. Silent, and it looks like a spectacular tail rather than a
broken calculation. Caught because the venue reported `n=1, mean=1431 ns,
p50=0 ns`, which cannot be true.

**A benchmark reporting a negative layer cost.** Adding market data appeared to
make the pipeline *faster*. Each stage ran once, and between-stage variance
exceeded the effect being measured. The benchmark now repeats, reports a
resolution floor, and refuses to quote differences below it.

**Zero meaning two things, twice.** `rate == 0` meant "unthrottled" in one place
and "stopped" in another, so the MAX button silently froze the market. One layer
up, `if (c.rate)` treated 0 as "field absent", so the command was discarded
before it arrived. Neither crashed; the venue reported itself healthy while
generating no orders.

**Instrumentation that changed what it measured.** Calling `ring->size()` each
consumer iteration to track a high-water mark read the producer's atomic,
dragging a cache line across cores on every message and costing ~2x throughput —
inside code whose entire design was about not doing that.

The general lesson, and the reason the benchmarks report sample counts,
resolution floors and achieved rather than requested rates: a number that cannot
be true is easier to catch than a number that is merely wrong.

## Build and run

```bash
make            # everything
make test       # all four correctness suites
```

**Benchmarks** (native, on controlled hardware — not in a container):

```bash
make bench-match      # matching engine, per operation
make bench-pipeline   # layered: engine → gateway → feed → subscriber
make bench            # feed handler vs std::map baseline
```

**Trading terminal:**

```bash
cd web && npm install ws
node venue_bridge.js          # http://localhost:8081
```

Depth ladder with 10 levels a side, order entry (limit / market / IOC), working
orders, execution history, time and sales, live statistics, and simulation
controls at 1K / 10K / 100K / max. Keyboard: `b` buy, `s` sell, `Esc` cancel all.

You trade as session 100 on your own account, and there is no special case for
you anywhere in the engine. Place a bid behind a simulated bid at the same price
and you fill second.

**Interactive explainer (WebAssembly):**

```bash
make wasm                     # clang → site/engine.wasm (85 KB, no imports)
cd site && python3 -m http.server 8000
```

`wasm/engine_api.cpp` is a thin C bridge over the unmodified headers in
`include/md/`: the gateway, matching engine, feed, replicator and simulator all
run in the browser exactly as they do natively. A scripted session produces
byte-identical output from the native and WebAssembly builds. The site is
static, so it deploys anywhere; `vercel.json` serves `site/`.

**Feed handler dashboard** (the other half of the project):

```bash
cd web && node bridge.js      # http://localhost:8080
```

## Layout

```
include/md/
  order_book.hpp     price-time priority book, O(1), allocation-free
  price_bitmap.hpp   three-level bitmap, O(1) best price
  order_index.hpp    open-addressed id map, backward-shift deletion
  exchange.hpp       matching engine, order types, self-match prevention
  gateway.hpp        sessions, id translation, validation, reports
  market_data.hpp    sequenced feed, snapshot, gap detection, replicator
  simulator.hpp      synthetic participants
  spsc_ring.hpp      lock-free queue, cache-line separated
  seqlock.hpp        conflated state publishing
  protocol.hpp       binary wire format, big-endian decode
  naive_book.hpp     std::map baseline, kept as a control
  huge_alloc.hpp     2 MiB page allocator (Linux)
  live_stats.hpp     log-linear histogram
  tsc.hpp            RDTSCP / mach_absolute_time / CNTVCT_EL0
src/                 venue, three benchmarks, feed-handler stream
tests/               four suites
web/                 WebSocket bridge, terminal, feed dashboard
wasm/                C bridge + build script for the browser engine
site/                static explainer page; engine.wasm is built from wasm/
```

## Known limits

Prices cap at 65,536 ticks — suits equities, not options or futures, which need
a sparse level structure. Matching is single-instrument; the engine takes a
symbol count and rejects out-of-range symbols, so multi-instrument is a loop
around a working matcher, but it is not written. No FOK: it needs a dry-run pass
to check fillability before committing, and that belongs after the walk is
proven. No gap recovery on the order-entry side. `Seqlock` reads a non-atomic
value while a writer may be writing it — standard practice, technically UB, and
the conforming version is slower.

Two test gaps I would rather name than leave for someone to find: ThreadSanitizer
has never been pointed at the seqlock (the concurrency test covers the ring), and
the market-data epoch test proves *changed ⇒ published* but not the converse,
which the replace path would currently fail.

This is a simulation of exchange mechanics. It is not an implementation of ITCH
or any production protocol, and the message set is deliberately smaller.
