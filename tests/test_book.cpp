// test_book.cpp — correctness first. A fast wrong book is worthless.
//
// The benchmark can only tell you the engine is quick. These tests are what let
// you claim it's right: FIFO priority survives churn, the bitmap summary stays
// consistent with the levels, the hash index survives backward-shift deletion,
// and the ring never loses or duplicates an element under real concurrency.

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <memory>
#include <set>
#include <thread>
#include <vector>

#include "md/feed_gen.hpp"
#include "md/order_book.hpp"
#include "md/price_bitmap.hpp"
#include "md/protocol.hpp"
#include "md/spsc_ring.hpp"

using namespace md;

static int g_failures = 0;
static int g_checks   = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        ++g_checks;                                                        \
        if (!(cond)) {                                                     \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);  \
            ++g_failures;                                                  \
        }                                                                  \
    } while (0)

static void test_bitmap() {
    std::printf("price bitmap\n");
    PriceBitmap b;
    CHECK(b.empty());
    CHECK(b.max() == -1);
    CHECK(b.min() == -1);

    b.set(0);
    b.set(65535);
    b.set(32768);
    CHECK(b.min() == 0);
    CHECK(b.max() == 65535);
    CHECK(b.test(32768));
    CHECK(!b.test(32769));

    CHECK(b.next_above(0) == 32768);
    CHECK(b.prev_below(65535) == 32768);
    CHECK(b.prev_below(0) == -1);
    CHECK(b.next_above(65535) == -1);

    b.clear(65535);
    CHECK(b.max() == 32768);
    b.clear(0);
    CHECK(b.min() == 32768);
    b.clear(32768);
    CHECK(b.empty());

    // Cascade: fill and drain a whole L1 word plus its neighbours.
    for (uint32_t p = 4096; p < 4096 + 200; ++p) b.set(p);
    CHECK(b.min() == 4096);
    CHECK(b.max() == 4295);
    for (uint32_t p = 4096; p < 4096 + 200; ++p) b.clear(p);
    CHECK(b.empty());

    // Randomised cross-check against a std::set oracle.
    std::mt19937 rng(7);
    std::set<uint32_t> oracle;
    for (int i = 0; i < 20000; ++i) {
        uint32_t p = rng() % PriceBitmap::kBits;
        if (oracle.count(p)) { oracle.erase(p); b.clear(p); }
        else                 { oracle.insert(p); b.set(p); }
    }
    CHECK(oracle.empty() ? b.empty() : (uint32_t)b.min() == *oracle.begin());
    CHECK(oracle.empty() ? b.empty() : (uint32_t)b.max() == *oracle.rbegin());
}

static void test_index_churn() {
    std::printf("order index (backward-shift deletion under churn)\n");
    OrderIndex idx(1024);
    // Deliberately collide: with tombstones this pattern degrades to a linear
    // scan and eventually a full table. With backward shift it stays flat.
    for (int round = 0; round < 200; ++round) {
        for (uint64_t k = 1; k <= 300; ++k) idx.insert(k + round * 1000, (uint32_t)k);
        for (uint64_t k = 1; k <= 300; ++k) CHECK(idx.find(k + round * 1000) == k);
        for (uint64_t k = 1; k <= 300; ++k) CHECK(idx.erase(k + round * 1000));
        CHECK(idx.size() == 0);
    }
    for (uint64_t k = 1; k <= 300; ++k) CHECK(idx.find(k) == OrderIndex::kNil);
}

static void test_fifo_priority() {
    std::printf("price-time priority\n");
    OrderBook b(1024);
    b.on_add(0, 100, 'B', 500, 10);
    b.on_add(0, 101, 'B', 500, 20);
    b.on_add(0, 102, 'B', 500, 30);

    auto q = b.queue_at(0, 'B', 500);
    CHECK(q.size() == 3 && q[0] == 100 && q[1] == 101 && q[2] == 102);
    CHECK(b.qty_at(0, 'B', 500) == 60);
    CHECK(b.best_bid(0) == 500);

    // Deleting from the middle must not disturb the ordering of the rest.
    b.on_delete(101);
    q = b.queue_at(0, 'B', 500);
    CHECK(q.size() == 2 && q[0] == 100 && q[1] == 102);
    CHECK(b.qty_at(0, 'B', 500) == 40);

    // Partial cancel keeps position.
    b.on_reduce(100, 4);
    q = b.queue_at(0, 'B', 500);
    CHECK(q[0] == 100);
    CHECK(b.qty_at(0, 'B', 500) == 36);

    // Reducing past zero removes the order entirely.
    b.on_reduce(100, 999);
    q = b.queue_at(0, 'B', 500);
    CHECK(q.size() == 1 && q[0] == 102);

    // A replace forfeits time priority: 102 must end up behind 103.
    b.on_add(0, 103, 'B', 500, 5);
    b.on_replace(102, 104, 500, 7);
    q = b.queue_at(0, 'B', 500);
    CHECK(q.size() == 2 && q[0] == 103 && q[1] == 104);

    // Emptying the level must clear the bitmap, not leave a phantom best bid.
    b.on_delete(103);
    b.on_delete(104);
    CHECK(b.best_bid(0) == -1);
    CHECK(b.orders_at(0, 'B', 500) == 0);
    CHECK(b.qty_at(0, 'B', 500) == 0);
}

static void test_best_prices() {
    std::printf("best bid/ask tracking\n");
    OrderBook b(4096);
    b.on_add(0, 1, 'B', 100, 5);
    b.on_add(0, 2, 'B', 105, 5);
    b.on_add(0, 3, 'B', 103, 5);
    b.on_add(0, 4, 'S', 110, 5);
    b.on_add(0, 5, 'S', 108, 5);
    b.on_add(0, 6, 'S', 115, 5);

    CHECK(b.best_bid(0) == 105);
    CHECK(b.best_ask(0) == 108);
    CHECK(!b.crossed(0));

    b.on_delete(2);                 // best bid falls back to 103
    CHECK(b.best_bid(0) == 103);
    b.on_delete(5);                 // best ask rises to 110
    CHECK(b.best_ask(0) == 110);

    // Symbols must be fully independent.
    b.on_add(1, 7, 'B', 900, 5);
    CHECK(b.best_bid(1) == 900);
    CHECK(b.best_bid(0) == 103);

    auto t = b.top(0);
    CHECK(t.bid_px == 103 && t.ask_px == 110);
    CHECK(t.bid_qty == 5 && t.ask_qty == 5);

    // The cached top must never disagree with the bitmap.
    for (uint16_t s = 0; s < 2; ++s) {
        CHECK(b.best_bid(s) == b.best_bid_slow(s));
        CHECK(b.best_ask(s) == b.best_ask_slow(s));
    }
}

// The cached best bid/ask is maintained incrementally, so a missed update would
// be silent and permanent. Hammer it against the bitmap after every single
// mutation, including the cases that move the touch: emptying the top level,
// adding through it, and replacing across it.
static void test_cached_top_never_drifts() {
    std::printf("cached top-of-book vs bitmap oracle\n");
    OrderBook b(1u << 16, 2);
    std::mt19937 rng(99);
    std::vector<uint64_t> live;
    uint64_t next_id = 1;
    uint64_t last_epoch[2] = {0, 0};

    for (int i = 0; i < 60000; ++i) {
        const uint16_t sym = rng() % 2;
        const int roll = rng() % 100;

        int32_t pre_bid = b.best_bid(sym), pre_ask = b.best_ask(sym);
        uint64_t pre_qb = pre_bid >= 0 ? b.qty_at(sym, 'B', pre_bid) : 0;
        uint64_t pre_qa = pre_ask >= 0 ? b.qty_at(sym, 'S', pre_ask) : 0;

        if (roll < 50 || live.empty()) {
            const bool buy = rng() & 1;
            const uint32_t px = 500 + (rng() % 60);
            b.on_add(sym, next_id, buy ? 'B' : 'S', px, 1 + (rng() % 20));
            live.push_back(next_id++);
        } else {
            const size_t k = rng() % live.size();
            if (roll < 75) {
                b.on_reduce(live[k], 1 + (rng() % 30));
            } else {
                b.on_delete(live[k]);
                live[k] = live.back();
                live.pop_back();
            }
        }

        // Invariant 1: cached == recomputed, on both sides of both symbols.
        for (uint16_t s = 0; s < 2; ++s) {
            CHECK(b.best_bid(s) == b.best_bid_slow(s));
            CHECK(b.best_ask(s) == b.best_ask_slow(s));
        }

        // Invariant 2: if the touch price or size at the touch changed, the
        // epoch must have advanced. A missed bump means a consumer silently
        // never sees the update.
        const int32_t post_bid = b.best_bid(sym), post_ask = b.best_ask(sym);
        const uint64_t post_qb = post_bid >= 0 ? b.qty_at(sym, 'B', post_bid) : 0;
        const uint64_t post_qa = post_ask >= 0 ? b.qty_at(sym, 'S', post_ask) : 0;
        const bool changed = post_bid != pre_bid || post_ask != pre_ask ||
                             post_qb != pre_qb || post_qa != pre_qa;
        if (changed) CHECK(b.tob_epoch(sym) != last_epoch[sym]);
        last_epoch[sym] = b.tob_epoch(sym);
    }
}

static void test_stale_references() {
    std::printf("malformed / stale input handling\n");
    OrderBook b(64);
    b.on_delete(999999);                    // never existed
    b.on_reduce(999999, 5);
    CHECK(b.unmatched() == 2);
    b.on_add(0, 1, 'B', PriceBitmap::kBits + 10, 5);  // price out of range
    b.on_add(0, 2, 'B', 100, 0);                      // zero qty
    CHECK(b.best_bid(0) == -1);
    CHECK(b.live_orders() == 0);
}

static void test_decode_roundtrip() {
    std::printf("wire decode round-trip\n");
    FeedConfig fc;
    fc.messages = 5000;
    fc.symbols  = 2;
    auto feed = generate_feed(fc);

    size_t n = 0, left = feed.size();
    const uint8_t* p = feed.data();
    Event e{};
    while (left) {
        size_t got = decode(p, left, e);
        CHECK(got > 0);
        if (!got) break;
        CHECK(e.symbol < fc.symbols);
        CHECK(e.exch_ts > 0);
        p += got; left -= got; ++n;
    }
    CHECK(n == fc.messages);

    // A truncated frame must be reported as incomplete, never mis-parsed.
    CHECK(decode(feed.data(), 5, e) == 0);
}

static void test_ring_concurrent() {
    std::printf("SPSC ring under real concurrency\n");
    constexpr size_t N = 500000;
    auto ring = std::make_unique<SpscRing<uint64_t, 1024>>();
    std::atomic<bool> done{false};
    uint64_t checksum = 0;

    std::thread prod([&] {
        for (uint64_t i = 1; i <= N; ++i)
            while (!ring->try_push(i)) std::this_thread::yield();
        done.store(true, std::memory_order_release);
    });
    std::thread cons([&] {
        uint64_t v, seen = 0, expect = 1;
        for (;;) {
            if (ring->try_pop(v)) {
                if (v != expect) { ++g_failures; std::printf("  FAIL order\n"); }
                ++expect;
                checksum += v;
                if (++seen == N) break;
            } else if (done.load(std::memory_order_acquire) &&
                       ring->size() == 0) {
                break;
            }
        }
    });
    prod.join(); cons.join();
    CHECK(checksum == N * (N + 1) / 2);   // nothing lost, nothing duplicated
    CHECK(ring->size() == 0);
}

static void test_book_invariants_on_full_feed() {
    std::printf("book invariants over a full synthetic session\n");
    FeedConfig fc;
    fc.messages = 300000;
    fc.symbols  = 3;
    auto feed = generate_feed(fc);

    OrderBook b(1u << 19);
    const uint8_t* p = feed.data();
    size_t left = feed.size();
    Event e{};
    while (left) {
        size_t n = decode(p, left, e);
        if (!n) break;
        b.apply(e);
        p += n; left -= n;
    }
    CHECK(b.applied() == fc.messages);
    CHECK(b.dropped() == 0);
    for (uint16_t s = 0; s < fc.symbols; ++s) {
        CHECK(b.best_bid(s) == b.best_bid_slow(s));  // cache held for 300K msgs
        CHECK(b.best_ask(s) == b.best_ask_slow(s));
        CHECK(!b.crossed(s));                       // never bid >= ask
        const int32_t bid = b.best_bid(s);
        if (bid >= 0) CHECK(b.orders_at(s, 'B', bid) > 0);  // bitmap agrees
        const int32_t ask = b.best_ask(s);
        if (ask >= 0) CHECK(b.orders_at(s, 'S', ask) > 0);
    }
}

int main() {
    std::printf("== correctness suite ==\n\n");
    test_bitmap();
    test_index_churn();
    test_fifo_priority();
    test_best_prices();
    test_cached_top_never_drifts();
    test_stale_references();
    test_decode_roundtrip();
    test_ring_concurrent();
    test_book_invariants_on_full_feed();

    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    if (g_failures == 0) std::printf("ALL TESTS PASSED\n");
    return g_failures == 0 ? 0 : 1;
}
