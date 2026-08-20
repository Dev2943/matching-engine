// test_market_data.cpp — is the published feed enough to rebuild the book?
//
// The central test is not "does the feed contain plausible messages" but "does
// a consumer who sees only the feed end up with the venue's exact book". That
// is the property a subscriber actually depends on, and it is falsifiable: run
// real order flow through the engine, replay the feed into a second book, and
// compare them order for order including queue position.

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#include "md/gateway.hpp"
#include "md/market_data.hpp"

using namespace md;

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        ++g_checks;                                                       \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

namespace {

NewOrder lim(uint64_t id, uint8_t side, uint32_t px, uint32_t qty) {
    NewOrder o;
    o.order_id = id; o.side = side; o.price = px; o.qty = qty;
    o.type = OrderType::Limit; o.ts = id * 10;
    return o;
}
size_t count_of(const std::vector<MdMessage>& v, MdType t) {
    size_t n = 0;
    for (const auto& m : v) if (m.type == t) ++n;
    return n;
}

}  // namespace

// ---------------------------------------------------------------------------

static void test_only_public_events_are_published() {
    std::printf("private order-entry events stay off the public feed\n");
    MatchingEngine e(4096, 1);
    MarketDataFeed f;

    e.submit(lim(1, 'B', 100, 10));
    f.publish(e);
    e.clear_output();

    // An accept is between the venue and one client. The feed carries the add
    // only, because that is what changed the book everyone can see.
    CHECK(f.messages().size() == 1);
    CHECK(f.messages()[0].type == MdType::AddOrder);
    CHECK(f.messages()[0].order_id == 1);
    CHECK(f.messages()[0].qty == 10);
    CHECK(f.messages()[0].side == 'B');
    f.drain();

    // A rejected order never existed publicly: no message at all.
    e.submit(lim(2, 'B', 100, 0));               // zero qty
    f.publish(e);
    e.clear_output();
    CHECK(f.messages().empty());
    f.drain();

    // An order that fills completely on arrival never rested, so it produces
    // executes but no add.
    e.submit(lim(3, 'S', 100, 10));
    f.publish(e);
    e.clear_output();
    CHECK(count_of(f.messages(), MdType::AddOrder) == 0);
    CHECK(count_of(f.messages(), MdType::Execute) == 1);
    CHECK(f.messages()[0].order_id == 1);        // names the MAKER
    CHECK(f.messages()[0].aggressor == 'S');
    CHECK(f.messages()[0].side == 'B');          // maker's side
}

static void test_execute_ordering() {
    std::printf("executes precede the add of a partially filled remainder\n");
    MatchingEngine e(4096, 1);
    MarketDataFeed f;
    e.submit(lim(1, 'S', 100, 4));
    f.publish(e); e.clear_output(); f.drain();

    e.submit(lim(2, 'B', 100, 10));              // fills 4, rests 6
    f.publish(e); e.clear_output();

    CHECK(f.messages().size() == 2);
    // If the add came first, a subscriber would briefly see a bid resting at
    // 100 while an offer at 100 was still on their book -- a crossed replica.
    CHECK(f.messages()[0].type == MdType::Execute);
    CHECK(f.messages()[1].type == MdType::AddOrder);
    CHECK(f.messages()[1].order_id == 2);
    CHECK(f.messages()[1].qty == 6);
    CHECK(f.messages()[0].seq < f.messages()[1].seq);
}

static void test_replica_matches_after_simple_flow() {
    std::printf("replica rebuilt from the feed matches the venue\n");
    MatchingEngine e(4096, 1);
    MarketDataFeed f;
    BookReplicator r(4096, 1);

    auto step = [&] { f.publish(e); e.clear_output();
                      r.apply_all(f.messages()); f.drain(); };

    e.submit(lim(1, 'B', 100, 10)); step();
    e.submit(lim(2, 'B', 100, 20)); step();      // queues behind order 1
    e.submit(lim(3, 'B', 99, 5));   step();
    e.submit(lim(4, 'S', 101, 7));  step();
    e.submit(lim(5, 'S', 100, 15)); step();      // takes 10 from 1, 5 from 2
    e.cancel(3);                    step();

    CHECK(!r.stale());
    CHECK(r.gaps() == 0);
    CHECK(books_agree(e.book(), r.book(), 0));
    CHECK(r.book().best_bid(0) == 100);
    CHECK(r.book().qty_at(0, 'B', 100) == 15);   // order 2's remainder
    const auto q = r.book().queue_at(0, 'B', 100);
    CHECK(q.size() == 1 && q[0] == 2);           // order 1 fully consumed
    CHECK(r.trades_seen() == 2);
    CHECK(r.traded_qty() == 15);
}

static void test_gap_detection() {
    std::printf("a dropped message makes the replica stale, not wrong\n");
    MatchingEngine e(4096, 1);
    MarketDataFeed f;
    BookReplicator r(4096, 1);

    e.submit(lim(1, 'B', 100, 10));
    e.submit(lim(2, 'B', 99, 10));
    e.submit(lim(3, 'B', 98, 10));
    f.publish(e); e.clear_output();
    const auto msgs = f.messages();
    CHECK(msgs.size() == 3);

    r.apply(msgs[0]);
    // msgs[1] is lost in transit.
    r.apply(msgs[2]);
    CHECK(r.gaps() == 1);
    CHECK(r.missed() == 1);
    CHECK(r.stale());
    // Critically: the replica did NOT apply the message it did receive. A book
    // missing one order silently is worse than a book that admits it is broken.
    CHECK(r.book().live_orders() == 1);
    CHECK(r.book().best_bid(0) == 100);

    // Further increments are refused while stale.
    f.drain();
    e.submit(lim(4, 'B', 97, 10));
    f.publish(e); e.clear_output();
    r.apply_all(f.messages());
    CHECK(r.stale());
    CHECK(r.book().live_orders() == 1);

    // A snapshot is the recovery path, and it works from any state.
    f.drain();
    f.snapshot(e.book(), 0);
    r.apply_all(f.messages());
    CHECK(!r.stale());
    CHECK(r.snapshots() == 1);
    CHECK(books_agree(e.book(), r.book(), 0));
    CHECK(r.book().live_orders() == 4);
}

static void test_snapshot_preserves_queue_order() {
    std::printf("snapshot preserves price-time priority\n");
    MatchingEngine e(4096, 1);
    MarketDataFeed f;
    BookReplicator r(4096, 1);

    e.submit(lim(1, 'B', 100, 5));
    e.submit(lim(2, 'B', 100, 5));
    e.submit(lim(3, 'B', 100, 5));
    e.submit(lim(4, 'S', 105, 5));
    e.clear_output();

    f.snapshot(e.book(), 0);
    r.apply_all(f.messages());
    CHECK(!r.stale());
    CHECK(books_agree(e.book(), r.book(), 0));

    // Queue order is the whole reason for an order-by-order feed: an aggregated
    // snapshot would restore 15 shares at 100 but lose who is first.
    const auto q = r.book().queue_at(0, 'B', 100);
    CHECK(q.size() == 3 && q[0] == 1 && q[1] == 2 && q[2] == 3);

    // And the restored replica must behave identically going forward.
    f.drain();
    e.submit(lim(9, 'S', 100, 6));               // takes 5 from 1, 1 from 2
    f.publish(e); e.clear_output();
    r.apply_all(f.messages());
    CHECK(books_agree(e.book(), r.book(), 0));
    const auto q2 = r.book().queue_at(0, 'B', 100);
    CHECK(q2.size() == 2 && q2[0] == 2 && q2[1] == 3);
    CHECK(r.book().qty_at(0, 'B', 100) == 9);
}

static void test_sequence_is_gapless() {
    std::printf("feed sequence is gapless and independent of engine sequence\n");
    MatchingEngine e(4096, 1);
    MarketDataFeed f;

    for (uint64_t i = 1; i <= 20; ++i)
        e.submit(lim(i, (i & 1) ? 'B' : 'S', (i & 1) ? 100 : 200, 10));
    f.publish(e);

    uint64_t prev = 0;
    for (const auto& m : f.messages()) { CHECK(m.seq == prev + 1); prev = m.seq; }
    CHECK(prev == f.sequence());
    // The engine burned many more sequence numbers on private acks. If the feed
    // shared that counter, subscribers would see gaps that were never losses.
    CHECK(e.sequence() > f.sequence());
}

// The real test: heavy multi-client flow through the gateway, replayed into a
// second book, compared continuously.
static void test_replica_under_load() {
    std::printf("replica tracks the venue under randomised multi-client flow\n");
    OrderGateway::Config cfg;
    cfg.num_symbols = 1;
    cfg.smp = SmpPolicy::CancelNewest;
    OrderGateway g(cfg);
    MarketDataFeed f;
    BookReplicator r(1u << 20, 1);

    // The gateway publishes market data as it drains the engine. Nothing else
    // can: by the time a caller looks, the engine's buffers are already clear.
    g.attach_feed(&f);
    for (int i = 1; i <= 4; ++i) g.open_session(i, 100 + (i % 2));

    std::mt19937 rng(90210);
    std::vector<std::vector<uint64_t>> live(5);
    uint64_t cl = 1;

    for (int i = 0; i < 40000; ++i) {
        const SessionId s = 1 + (rng() % 4);
        const int roll = rng() % 100;

        if (roll < 18 && !live[s].empty()) {
            const size_t k = rng() % live[s].size();
            ClientCancel c;
            c.session = s; c.cl_ord_id = cl++; c.orig_cl_ord_id = live[s][k];
            g.on_cancel(c);
            live[s][k] = live[s].back();
            live[s].pop_back();
        } else {
            ClientNewOrder o;
            o.session = s; o.cl_ord_id = cl; o.ts = i;
            o.side = (rng() & 1) ? 'B' : 'S';
            o.price = 950 + (rng() % 100);
            o.qty = 1 + (rng() % 40);
            if (roll >= 95) o.type = OrderType::Market;
            g.on_new_order(o);
            const uint64_t exch = g.exchange_id_for(s, cl);
            if (exch && g.engine().book().has_order(exch)) live[s].push_back(cl);
            ++cl;
        }
        g.clear_reports();
        r.apply_all(f.messages());
        f.drain();

        // Compare continuously, not just at the end. A replica that diverges
        // mid-run and drifts back into agreement would pass a single final
        // check -- and divergence that repairs itself is still divergence: a
        // subscriber acted on a wrong book in between. books_agree walks every
        // level, so this samples rather than running on every command.
        if ((i % 250) == 0) {
            CHECK(books_agree(g.engine().book(), r.book(), 0));
            CHECK(!r.stale());
            CHECK(r.gaps() == 0);
            if (g_failures > 3) {
                std::printf("   diverged at command %d\n", i);
                break;
            }
        }
    }

    CHECK(r.gaps() == 0);
    CHECK(!r.stale());
    std::printf("   %llu commands, %llu md messages, replica %llu orders vs "
                "venue %llu\n",
                (unsigned long long)cl,
                (unsigned long long)f.sequence(),
                (unsigned long long)r.book().live_orders(),
                (unsigned long long)g.engine().book().live_orders());
    CHECK(books_agree(g.engine().book(), r.book(), 0));
}

int main() {
    std::printf("== market data feed ==\n\n");
    test_only_public_events_are_published();
    test_execute_ordering();
    test_replica_matches_after_simple_flow();
    test_gap_detection();
    test_snapshot_preserves_queue_order();
    test_sequence_is_gapless();
    test_replica_under_load();

    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    if (g_failures == 0) std::printf("ALL MARKET DATA TESTS PASSED\n");
    return g_failures == 0 ? 0 : 1;
}
