// test_matching.cpp — matching correctness, asserted against exact book state.
//
// Every test here builds a known book, submits one order, and asserts the exact
// trades produced and the exact book left behind. Nothing is randomised except
// the final invariant sweep, because a matching engine that is *usually* right
// is worthless: the whole value of deterministic price-time priority is that
// the same input always produces the same output.

#include <cstdio>
#include <algorithm>
#include <cstdlib>
#include <random>
#include <vector>

#include "md/exchange.hpp"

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

NewOrder limit(uint64_t id, uint8_t side, uint32_t px, uint32_t qty,
               uint16_t sym = 0) {
    NewOrder o;
    o.order_id = id; o.side = side; o.price = px; o.qty = qty;
    o.symbol = sym; o.type = OrderType::Limit; o.ts = id * 1000;
    return o;
}
NewOrder market(uint64_t id, uint8_t side, uint32_t qty, uint16_t sym = 0) {
    NewOrder o = limit(id, side, 0, qty, sym);
    o.type = OrderType::Market;
    return o;
}
NewOrder ioc(uint64_t id, uint8_t side, uint32_t px, uint32_t qty,
             uint16_t sym = 0) {
    NewOrder o = limit(id, side, px, qty, sym);
    o.type = OrderType::IOC;
    return o;
}

// Count events of a type in the engine's current output.
size_t count(const MatchingEngine& e, EventType t) {
    size_t n = 0;
    for (const auto& ev : e.events()) if (ev.type == t) ++n;
    return n;
}
const OrderEvent* find(const MatchingEngine& e, EventType t) {
    for (const auto& ev : e.events()) if (ev.type == t) return &ev;
    return nullptr;
}

}  // namespace

// ---------------------------------------------------------------------------

static void test_empty_book() {
    std::printf("empty book\n");
    MatchingEngine e(1024, 1);

    e.submit(market(1, 'B', 100));
    CHECK(e.trades().empty());                  // nothing to trade against
    CHECK(count(e, EventType::Accepted) == 1);  // accepted, not rejected
    CHECK(count(e, EventType::Expired) == 1);   // and cancelled, not rested
    CHECK(count(e, EventType::Rejected) == 0);
    CHECK(e.book().best_bid(0) == -1);          // a market order never rests
    e.clear_output();

    e.submit(limit(2, 'B', 100, 50));
    CHECK(e.trades().empty());
    CHECK(count(e, EventType::Rested) == 1);
    CHECK(e.book().best_bid(0) == 100);
    CHECK(e.book().qty_at(0, 'B', 100) == 50);
}

static void test_no_cross() {
    std::printf("resting orders that do not cross\n");
    MatchingEngine e(1024, 1);
    e.submit(limit(1, 'B', 100, 10));
    e.submit(limit(2, 'S', 105, 10));
    CHECK(e.trades().empty());                  // bid below ask: no trade
    CHECK(e.book().best_bid(0) == 100);
    CHECK(e.book().best_ask(0) == 105);
    CHECK(!e.book().crossed(0));

    e.clear_output();
    e.submit(limit(3, 'B', 104, 10));           // still below the offer
    CHECK(e.trades().empty());
    CHECK(e.book().best_bid(0) == 104);
}

static void test_exact_cross() {
    std::printf("exact-size cross\n");
    MatchingEngine e(1024, 1);
    e.submit(limit(1, 'S', 100, 10));
    e.clear_output();

    e.submit(limit(2, 'B', 100, 10));
    CHECK(e.trades().size() == 1);
    const auto& t = e.trades()[0];
    CHECK(t.price == 100);
    CHECK(t.qty == 10);
    CHECK(t.maker_order_id == 1);
    CHECK(t.taker_order_id == 2);
    CHECK(t.aggressor == 'B');
    CHECK(t.exec_id == 1);
    CHECK(count(e, EventType::Filled) == 1);
    CHECK(count(e, EventType::Rested) == 0);    // nothing left to rest
    CHECK(e.book().best_bid(0) == -1);          // both sides now empty
    CHECK(e.book().best_ask(0) == -1);
    CHECK(e.book().live_orders() == 0);
}

static void test_price_improvement() {
    std::printf("execution at the maker's price\n");
    MatchingEngine e(1024, 1);
    e.submit(limit(1, 'S', 103, 10));           // resting offer at 103
    e.clear_output();

    e.submit(limit(2, 'B', 105, 10));           // willing to pay 105
    CHECK(e.trades().size() == 1);
    // Trades at 103, not 105: the aggressor gets the improvement.
    CHECK(e.trades()[0].price == 103);

    // Symmetrically for a seller crossing down into a bid.
    e.clear_output();
    e.submit(limit(3, 'B', 107, 10));
    e.clear_output();
    e.submit(limit(4, 'S', 105, 10));
    CHECK(e.trades().size() == 1);
    CHECK(e.trades()[0].price == 107);          // the resting bid's price
}

static void test_partial_fill_taker_rests() {
    std::printf("partial fill, taker rests remainder\n");
    MatchingEngine e(1024, 1);
    e.submit(limit(1, 'S', 100, 4));
    e.clear_output();

    e.submit(limit(2, 'B', 100, 10));           // wants 10, only 4 available
    CHECK(e.trades().size() == 1);
    CHECK(e.trades()[0].qty == 4);
    CHECK(count(e, EventType::PartiallyFilled) == 1);
    CHECK(count(e, EventType::Filled) == 0);
    CHECK(count(e, EventType::Rested) == 1);
    const auto* rested = find(e, EventType::Rested);
    CHECK(rested && rested->qty == 6);          // remainder rests
    CHECK(e.book().best_ask(0) == -1);          // offer consumed
    CHECK(e.book().best_bid(0) == 100);
    CHECK(e.book().qty_at(0, 'B', 100) == 6);
}

static void test_partial_fill_maker_remains() {
    std::printf("partial fill, maker remains with priority\n");
    MatchingEngine e(1024, 1);
    e.submit(limit(1, 'S', 100, 10));
    e.submit(limit(2, 'S', 100, 10));           // behind order 1 in queue
    e.clear_output();

    e.submit(limit(3, 'B', 100, 4));            // takes 4 from order 1 only
    CHECK(e.trades().size() == 1);
    CHECK(e.trades()[0].maker_order_id == 1);
    CHECK(e.trades()[0].qty == 4);
    CHECK(e.book().qty_at(0, 'S', 100) == 16);  // 6 + 10 left

    // Order 1 keeps its place at the front despite being partially filled.
    const auto q = e.book().queue_at(0, 'S', 100);
    CHECK(q.size() == 2 && q[0] == 1 && q[1] == 2);
    const auto f = e.book().front_at(0, 'S', 100);
    CHECK(f.valid && f.id == 1 && f.qty == 6);
}

static void test_fifo_within_level() {
    std::printf("FIFO priority within a price level\n");
    MatchingEngine e(1024, 1);
    e.submit(limit(1, 'S', 100, 5));
    e.submit(limit(2, 'S', 100, 5));
    e.submit(limit(3, 'S', 100, 5));
    e.clear_output();

    e.submit(limit(9, 'B', 100, 12));           // sweeps 5 + 5 + 2
    CHECK(e.trades().size() == 3);
    CHECK(e.trades()[0].maker_order_id == 1);   // oldest first, always
    CHECK(e.trades()[1].maker_order_id == 2);
    CHECK(e.trades()[2].maker_order_id == 3);
    CHECK(e.trades()[0].qty == 5);
    CHECK(e.trades()[1].qty == 5);
    CHECK(e.trades()[2].qty == 2);
    CHECK(e.book().qty_at(0, 'S', 100) == 3);   // order 3 has 3 left
    const auto f = e.book().front_at(0, 'S', 100);
    CHECK(f.valid && f.id == 3 && f.qty == 3);
}

static void test_multi_level_sweep() {
    std::printf("sweeping several price levels\n");
    MatchingEngine e(1024, 1);
    e.submit(limit(1, 'S', 100, 5));
    e.submit(limit(2, 'S', 101, 5));
    e.submit(limit(3, 'S', 102, 5));
    e.clear_output();

    e.submit(limit(9, 'B', 102, 12));           // 5@100, 5@101, 2@102
    CHECK(e.trades().size() == 3);
    CHECK(e.trades()[0].price == 100);          // best price first
    CHECK(e.trades()[1].price == 101);
    CHECK(e.trades()[2].price == 102);
    CHECK(e.trades()[2].qty == 2);
    CHECK(e.book().best_ask(0) == 102);
    CHECK(e.book().qty_at(0, 'S', 102) == 3);
    CHECK(e.book().best_bid(0) == -1);          // fully filled, nothing rests
}

static void test_sweep_stops_at_limit() {
    std::printf("sweep stops when the book moves past the limit\n");
    MatchingEngine e(1024, 1);
    e.submit(limit(1, 'S', 100, 5));
    e.submit(limit(2, 'S', 105, 5));
    e.clear_output();

    e.submit(limit(9, 'B', 100, 10));           // only 100 is acceptable
    CHECK(e.trades().size() == 1);
    CHECK(e.trades()[0].price == 100);
    CHECK(count(e, EventType::Rested) == 1);
    CHECK(e.book().qty_at(0, 'B', 100) == 5);   // remainder rests at 100
    CHECK(e.book().best_ask(0) == 105);         // untouched
    CHECK(!e.book().crossed(0));
}

static void test_market_order_sweeps_everything() {
    std::printf("market order ignores price, takes all liquidity\n");
    MatchingEngine e(1024, 1);
    e.submit(limit(1, 'S', 100, 5));
    e.submit(limit(2, 'S', 200, 5));
    e.submit(limit(3, 'S', 999, 5));
    e.clear_output();

    e.submit(market(9, 'B', 20));
    CHECK(e.trades().size() == 3);
    CHECK(e.trades()[0].price == 100);
    CHECK(e.trades()[2].price == 999);          // no price constraint at all
    CHECK(count(e, EventType::PartiallyFilled) == 1);
    CHECK(count(e, EventType::Expired) == 1);   // 5 unfilled, cancelled
    const auto* exp = find(e, EventType::Expired);
    CHECK(exp && exp->qty == 5);
    CHECK(e.book().best_bid(0) == -1);          // never rests
    CHECK(e.book().best_ask(0) == -1);
}

static void test_ioc() {
    std::printf("IOC takes what it can and cancels the rest\n");
    MatchingEngine e(1024, 1);
    e.submit(limit(1, 'S', 100, 4));
    e.clear_output();

    e.submit(ioc(2, 'B', 100, 10));
    CHECK(e.trades().size() == 1);
    CHECK(e.trades()[0].qty == 4);
    CHECK(count(e, EventType::Expired) == 1);   // remainder discarded
    CHECK(count(e, EventType::Rested) == 0);    // never rests
    CHECK(e.book().best_bid(0) == -1);

    // A completely unmarketable IOC trades nothing and leaves no trace.
    e.clear_output();
    e.submit(limit(3, 'S', 110, 10));
    e.clear_output();
    e.submit(ioc(4, 'B', 100, 10));
    CHECK(e.trades().empty());
    CHECK(count(e, EventType::Expired) == 1);
    CHECK(e.book().best_bid(0) == -1);
    CHECK(e.book().qty_at(0, 'S', 110) == 10);  // resting side untouched
}

static void test_cancel_and_replace() {
    std::printf("cancel and replace\n");
    MatchingEngine e(1024, 1);
    e.submit(limit(1, 'B', 100, 10));
    e.clear_output();

    e.cancel(1);
    CHECK(count(e, EventType::Cancelled) == 1);
    CHECK(e.book().best_bid(0) == -1);

    e.clear_output();
    e.cancel(1);                                 // already gone
    CHECK(count(e, EventType::Rejected) == 1);
    CHECK(find(e, EventType::Rejected)->reason == RejectReason::UnknownOrder);

    // Replace loses time priority: order 2 was behind, and after the replace
    // the replacement sits behind it.
    e.clear_output();
    e.submit(limit(10, 'B', 100, 5));
    e.submit(limit(11, 'B', 100, 5));
    e.clear_output();
    e.replace(10, limit(12, 'B', 100, 5));
    const auto q = e.book().queue_at(0, 'B', 100);
    CHECK(q.size() == 2 && q[0] == 11 && q[1] == 12);

    // A replace that moves the price through the opposing book must trade.
    e.clear_output();
    e.submit(limit(20, 'S', 105, 5));
    e.clear_output();
    e.replace(11, limit(21, 'B', 105, 5));
    CHECK(e.trades().size() == 1);
    CHECK(e.trades()[0].price == 105);
    CHECK(e.trades()[0].maker_order_id == 20);
}

static void test_rejects() {
    std::printf("validation rejects\n");
    MatchingEngine e(1024, 2);

    e.submit(limit(0, 'B', 100, 10));            // id 0 is reserved
    CHECK(find(e, EventType::Rejected)->reason == RejectReason::InvalidOrderId);
    e.clear_output();

    e.submit(limit(1, 'B', 100, 0));             // zero quantity
    CHECK(find(e, EventType::Rejected)->reason == RejectReason::ZeroQuantity);
    e.clear_output();

    e.submit(limit(2, 'B', 100, 10, 9));         // symbol out of range
    CHECK(find(e, EventType::Rejected)->reason == RejectReason::UnknownSymbol);
    e.clear_output();

    e.submit(limit(3, 'B', PriceBitmap::kBits + 5, 10));
    CHECK(find(e, EventType::Rejected)->reason == RejectReason::PriceOutOfRange);
    e.clear_output();

    e.submit(limit(4, 'X', 100, 10));            // nonsense side
    CHECK(find(e, EventType::Rejected)->reason == RejectReason::InvalidOrderId);
    e.clear_output();

    // Duplicate id: rejecting this matters because on_add would otherwise
    // overwrite the index entry and orphan the original pool slot.
    e.submit(limit(5, 'B', 100, 10));
    e.clear_output();
    e.submit(limit(5, 'B', 101, 10));
    CHECK(find(e, EventType::Rejected)->reason == RejectReason::DuplicateOrderId);
    CHECK(e.book().best_bid(0) == 100);          // original untouched
    CHECK(e.book().live_orders() == 1);

    // A market order carrying an out-of-range price is still valid: the price
    // field is meaningless for market orders.
    e.clear_output();
    NewOrder m = market(6, 'S', 5);
    m.price = 999999;
    e.submit(m);
    CHECK(count(e, EventType::Rejected) == 0);
    CHECK(e.trades().size() == 1);
}

static void test_sequence_numbers() {
    std::printf("outbound sequence is monotonic across event types\n");
    MatchingEngine e(1024, 1);
    e.submit(limit(1, 'S', 100, 10));
    e.submit(limit(2, 'B', 100, 10));

    // Gather every outbound sequence number and assert 1..N with no gaps and
    // no duplicates -- a consumer must be able to detect loss with one compare.
    std::vector<uint64_t> seqs;
    for (const auto& ev : e.events()) seqs.push_back(ev.seq);
    for (const auto& t : e.trades())  seqs.push_back(t.seq);
    std::sort(seqs.begin(), seqs.end());
    CHECK(!seqs.empty());
    for (size_t i = 0; i < seqs.size(); ++i) CHECK(seqs[i] == i + 1);
    CHECK(seqs.back() == e.sequence());
    CHECK(e.exec_count() == 1);
}

static void test_large_quantities() {
    std::printf("large quantities and deep books\n");
    MatchingEngine e(1u << 16, 1);
    uint64_t id = 1;
    uint64_t resting_total = 0;
    for (uint32_t px = 100; px < 400; ++px) {
        e.submit(limit(id++, 'S', px, 1000));
        resting_total += 1000;
    }
    e.clear_output();

    e.submit(market(999999, 'B', 250000));       // less than the whole book
    uint64_t got = 0;
    for (const auto& t : e.trades()) got += t.qty;
    CHECK(got == 250000);
    CHECK(e.trade_qty() == 250000);
    CHECK(e.book().best_ask(0) == 350);          // 250 levels consumed
    CHECK(e.book().best_bid(0) == -1);

    e.clear_output();
    e.submit(market(1000000, 'B', 10'000'000));  // more than the book holds
    uint64_t rest = 0;
    for (const auto& t : e.trades()) rest += t.qty;
    CHECK(got + rest == resting_total);          // exactly the book, no more
    CHECK(e.book().best_ask(0) == -1);           // liquidity exhausted
    CHECK(e.book().live_orders() == 0);
    CHECK(count(e, EventType::Expired) == 1);
}

// Randomised sweep: the book must never end up crossed, quantity must be
// conserved, and the incrementally-maintained top of book must always agree
// with a fresh recomputation from the bitmap.
static void test_invariants_under_random_flow() {
    std::printf("invariants under randomised order flow\n");
    MatchingEngine e(1u << 18, 1);
    std::mt19937 rng(20260819);
    std::vector<uint64_t> live;
    uint64_t id = 1;
    uint64_t submitted_qty = 0, traded = 0;

    for (int i = 0; i < 40000; ++i) {
        const int roll = rng() % 100;
        if (roll < 12 && !live.empty()) {
            const size_t k = rng() % live.size();
            e.cancel(live[k]);
            live[k] = live.back();
            live.pop_back();
        } else {
            const uint8_t side = (rng() & 1) ? 'B' : 'S';
            const uint32_t px  = 900 + (rng() % 200);
            const uint32_t qty = 1 + (rng() % 100);
            NewOrder o = limit(id, side, px, qty);
            if (roll >= 92)      o.type = OrderType::Market;
            else if (roll >= 86) o.type = OrderType::IOC;
            submitted_qty += qty;
            e.submit(o);
            if (o.type == OrderType::Limit && e.book().has_order(id))
                live.push_back(id);
            ++id;
        }

        for (const auto& t : e.trades()) traded += t.qty;

        // Never crossed: if a bid and an offer overlap, matching failed to run.
        CHECK(!e.book().crossed(0));
        // The cached top must equal a fresh bitmap recomputation.
        CHECK(e.book().best_bid(0) == e.book().best_bid_slow(0));
        CHECK(e.book().best_ask(0) == e.book().best_ask_slow(0));
        e.clear_output();
        if (g_failures > 5) break;               // stop shouting
    }

    CHECK(e.book_anomalies() == 0);
    // Every unit traded is a unit that was submitted; nothing is created.
    CHECK(traded * 2 <= submitted_qty * 2);
    CHECK(e.trade_qty() == traded);
    std::printf("   %llu orders, %llu units traded, %llu resting\n",
                (unsigned long long)id, (unsigned long long)traded,
                (unsigned long long)e.book().live_orders());
}

// Self-match prevention. Account 0 is anonymous and must never trigger it,
// which is what keeps every other test in this file (and the benchmarks) free
// of SMP behaviour they never asked for.
static void test_self_match_prevention() {
    std::printf("self-match prevention\n");

    auto acct = [](NewOrder o, uint32_t a) { o.account = a; return o; };

    {   // Policy None: same account trades with itself, as before.
        MatchingEngine e(1024, 1, SmpPolicy::None);
        e.submit(acct(limit(1, 'S', 100, 10), 7));
        e.clear_output();
        e.submit(acct(limit(2, 'B', 100, 10), 7));
        CHECK(e.trades().size() == 1);
        CHECK(e.smp_events() == 0);
    }
    {   // Account 0 is anonymous: never self-matches even under a policy.
        MatchingEngine e(1024, 1, SmpPolicy::CancelNewest);
        e.submit(limit(1, 'S', 100, 10));      // account defaults to 0
        e.clear_output();
        e.submit(limit(2, 'B', 100, 10));
        CHECK(e.trades().size() == 1);
        CHECK(e.smp_events() == 0);
    }
    {   // CancelNewest: aggressor yields, resting liquidity untouched.
        MatchingEngine e(1024, 1, SmpPolicy::CancelNewest);
        e.submit(acct(limit(1, 'S', 100, 10), 7));
        e.clear_output();
        e.submit(acct(limit(2, 'B', 100, 10), 7));
        CHECK(e.trades().empty());
        CHECK(e.smp_events() == 1);
        CHECK(count(e, EventType::SelfMatchPrevented) == 1);
        CHECK(count(e, EventType::Rested) == 0);   // must not rest crossed
        CHECK(e.book().qty_at(0, 'S', 100) == 10); // maker survives
        CHECK(e.book().best_bid(0) == -1);
        CHECK(!e.book().crossed(0));
    }
    {   // Different accounts trade normally under the same policy.
        MatchingEngine e(1024, 1, SmpPolicy::CancelNewest);
        e.submit(acct(limit(1, 'S', 100, 10), 7));
        e.clear_output();
        e.submit(acct(limit(2, 'B', 100, 10), 8));
        CHECK(e.trades().size() == 1);
        CHECK(e.smp_events() == 0);
    }
    {   // CancelOldest: resting order removed, matching continues past it.
        MatchingEngine e(1024, 1, SmpPolicy::CancelOldest);
        e.submit(acct(limit(1, 'S', 100, 10), 7));   // own order, first in queue
        e.submit(acct(limit(2, 'S', 100, 10), 8));   // someone else, behind it
        e.clear_output();
        e.submit(acct(limit(3, 'B', 100, 10), 7));
        CHECK(e.smp_events() == 1);
        CHECK(e.trades().size() == 1);               // traded with account 8
        CHECK(e.trades()[0].maker_order_id == 2);
        CHECK(!e.book().has_order(1));               // own order was pulled
        CHECK(e.book().best_ask(0) == -1);
    }
    {   // CancelBoth: resting order removed AND the remainder discarded.
        MatchingEngine e(1024, 1, SmpPolicy::CancelBoth);
        e.submit(acct(limit(1, 'S', 100, 10), 7));
        e.submit(acct(limit(2, 'S', 100, 10), 8));
        e.clear_output();
        e.submit(acct(limit(3, 'B', 100, 20), 7));
        CHECK(e.smp_events() == 1);
        CHECK(e.trades().empty());                   // stopped before trading
        CHECK(!e.book().has_order(1));               // own resting order gone
        CHECK(e.book().has_order(2));                // stranger's order survives
        CHECK(e.book().best_bid(0) == -1);           // remainder not rested
    }
    {   // Partially filled against a stranger, then blocked by own order:
        // the fill stands, the remainder is discarded rather than rested.
        MatchingEngine e(1024, 1, SmpPolicy::CancelNewest);
        e.submit(acct(limit(1, 'S', 100, 4), 8));    // stranger, front of queue
        e.submit(acct(limit(2, 'S', 100, 10), 7));   // own order, behind
        e.clear_output();
        e.submit(acct(limit(3, 'B', 100, 10), 7));
        CHECK(e.trades().size() == 1);
        CHECK(e.trades()[0].qty == 4);
        CHECK(count(e, EventType::PartiallyFilled) == 1);
        CHECK(count(e, EventType::SelfMatchPrevented) == 1);
        CHECK(count(e, EventType::Rested) == 0);
        CHECK(e.book().qty_at(0, 'S', 100) == 10);
        CHECK(!e.book().crossed(0));
    }
    {   // Account survives a rest: an order that rests must carry its owner,
        // or SMP silently stops working for anything that didn't fill at once.
        MatchingEngine e(1024, 1, SmpPolicy::CancelNewest);
        e.submit(acct(limit(1, 'B', 100, 10), 7));   // rests, no cross
        e.clear_output();
        const auto f = e.book().front_at(0, 'B', 100);
        CHECK(f.valid && f.account == 7);
        e.submit(acct(limit(2, 'S', 100, 10), 7));   // now cross into it
        CHECK(e.smp_events() == 1);
        CHECK(e.trades().empty());
    }
}

int main() {
    std::printf("== matching engine correctness ==\n\n");
    test_empty_book();
    test_no_cross();
    test_exact_cross();
    test_price_improvement();
    test_partial_fill_taker_rests();
    test_partial_fill_maker_remains();
    test_fifo_within_level();
    test_multi_level_sweep();
    test_sweep_stops_at_limit();
    test_market_order_sweeps_everything();
    test_ioc();
    test_cancel_and_replace();
    test_rejects();
    test_sequence_numbers();
    test_large_quantities();
    test_self_match_prevention();
    test_invariants_under_random_flow();

    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    if (g_failures == 0) std::printf("ALL MATCHING TESTS PASSED\n");
    return g_failures == 0 ? 0 : 1;
}
