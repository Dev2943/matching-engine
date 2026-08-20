// test_gateway.cpp — the boundary between untrusted clients and the engine.
//
// These tests target what only a gateway can get wrong. Matching correctness
// lives in test_matching.cpp and is not re-tested here; what matters here is
// identity, ownership, and translation.

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#include "md/gateway.hpp"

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

ClientNewOrder nord(SessionId s, uint64_t cl, uint8_t side, uint32_t px,
                    uint32_t qty, OrderType t = OrderType::Limit) {
    ClientNewOrder c;
    c.session = s; c.cl_ord_id = cl; c.side = side; c.price = px;
    c.qty = qty; c.type = t; c.ts = cl * 100;
    return c;
}
ClientCancel xcan(SessionId s, uint64_t cl, uint64_t orig) {
    ClientCancel c; c.session = s; c.cl_ord_id = cl; c.orig_cl_ord_id = orig;
    c.ts = cl * 100; return c;
}

size_t count(const OrderGateway& g, ReportType t) {
    size_t n = 0;
    for (const auto& r : g.reports()) if (r.type == t) ++n;
    return n;
}
const ExecutionReport* find(const OrderGateway& g, ReportType t) {
    for (const auto& r : g.reports()) if (r.type == t) return &r;
    return nullptr;
}
// Reports addressed to one session only.
std::vector<ExecutionReport> forSession(const OrderGateway& g, SessionId s) {
    std::vector<ExecutionReport> out;
    for (const auto& r : g.reports()) if (r.session == s) out.push_back(r);
    return out;
}

}  // namespace

// ---------------------------------------------------------------------------

static void test_sessions() {
    std::printf("session lifecycle\n");
    OrderGateway g;

    CHECK(g.open_session(1, 100));
    CHECK(!g.open_session(1, 100));         // already open
    CHECK(!g.open_session(0, 100));         // 0 is reserved
    CHECK(g.open_sessions() == 1);

    g.on_new_order(nord(99, 1, 'B', 100, 10));   // unknown session
    CHECK(count(g, ReportType::Reject) == 1);
    CHECK(find(g, ReportType::Reject)->reject == GatewayReject::UnknownSession);
    CHECK(g.engine().book().live_orders() == 0); // never reached the engine
    g.clear_reports();

    // Closing a session pulls its resting liquidity: an order with nobody to
    // report to must not stay in the book.
    g.on_new_order(nord(1, 1, 'B', 100, 10));
    CHECK(g.engine().book().live_orders() == 1);
    g.clear_reports();
    g.close_session(1);
    CHECK(g.engine().book().live_orders() == 0);
    CHECK(g.open_sessions() == 0);
}

static void test_client_id_namespaces_are_per_session() {
    std::printf("two clients may both use client order id 1\n");
    OrderGateway g;
    g.open_session(1, 100);
    g.open_session(2, 200);

    g.on_new_order(nord(1, 1, 'B', 100, 10));
    g.on_new_order(nord(2, 1, 'B', 101, 10));   // same cl_ord_id, other session

    // Neither is rejected: the key is (session, cl_ord_id), not cl_ord_id.
    CHECK(count(g, ReportType::Reject) == 0);
    CHECK(g.engine().book().live_orders() == 2);

    const uint64_t a = g.exchange_id_for(1, 1);
    const uint64_t b = g.exchange_id_for(2, 1);
    CHECK(a != 0 && b != 0 && a != b);          // distinct exchange ids
    g.clear_reports();

    // A duplicate WITHIN a session is still refused.
    g.on_new_order(nord(1, 1, 'B', 100, 10));
    CHECK(find(g, ReportType::Reject)->reject == GatewayReject::DuplicateClOrdId);
    CHECK(g.engine().book().live_orders() == 2);
}

static void test_ownership() {
    std::printf("a client cannot cancel another client's order\n");
    OrderGateway g;
    g.open_session(1, 100);
    g.open_session(2, 200);
    g.on_new_order(nord(1, 1, 'B', 100, 10));
    g.clear_reports();

    // Session 2 names client order id 1 -- which is session 1's order, and
    // also an id session 2 has never used.
    g.on_cancel(xcan(2, 50, 1));
    CHECK(count(g, ReportType::Cancelled) == 0);
    CHECK(find(g, ReportType::Reject)->reject == GatewayReject::UnknownClOrdId);
    CHECK(g.engine().book().live_orders() == 1);   // untouched
    g.clear_reports();

    g.on_cancel(xcan(1, 50, 1));                   // the owner may
    CHECK(count(g, ReportType::Cancelled) == 1);
    CHECK(g.engine().book().live_orders() == 0);
    g.clear_reports();

    g.on_cancel(xcan(1, 51, 1));                   // already gone
    CHECK(find(g, ReportType::Reject)->reject == GatewayReject::UnknownClOrdId);
}

static void test_both_sides_of_a_fill_are_reported() {
    std::printf("a trade reports to maker and taker\n");
    OrderGateway g;
    g.open_session(1, 100);   // maker
    g.open_session(2, 200);   // taker

    g.on_new_order(nord(1, 10, 'S', 100, 10));
    g.clear_reports();
    g.on_new_order(nord(2, 20, 'B', 100, 10));

    const auto maker = forSession(g, 1);
    const auto taker = forSession(g, 2);
    CHECK(maker.size() == 1);                  // the resting side gets a fill
    CHECK(taker.size() >= 2);                  // ack + fill

    CHECK(maker[0].type == ReportType::Fill);
    CHECK(maker[0].cl_ord_id == 10);           // in the MAKER's id space
    CHECK(maker[0].qty == 10);
    CHECK(maker[0].leaves_qty == 0);
    CHECK(maker[0].price == 100);
    CHECK(maker[0].side == 'S');

    const ExecutionReport* tf = nullptr;
    for (const auto& r : taker) if (r.type == ReportType::Fill) tf = &r;
    CHECK(tf != nullptr);
    CHECK(tf && tf->cl_ord_id == 20);          // and the TAKER's
    CHECK(tf && tf->exec_id == maker[0].exec_id);  // same execution
    CHECK(tf && tf->side == 'B');
}

static void test_leaves_quantity() {
    std::printf("leaves quantity tracks through partial fills\n");
    OrderGateway g;
    g.open_session(1, 100);
    g.open_session(2, 200);

    g.on_new_order(nord(1, 10, 'S', 100, 10));   // resting 10
    g.clear_reports();

    g.on_new_order(nord(2, 20, 'B', 100, 4));    // takes 4
    const auto maker = forSession(g, 1);
    CHECK(maker.size() == 1);
    CHECK(maker[0].type == ReportType::PartialFill);
    CHECK(maker[0].leaves_qty == 6);             // 10 - 4 still working
    g.clear_reports();

    g.on_new_order(nord(2, 21, 'B', 100, 6));    // takes the rest
    const auto maker2 = forSession(g, 1);
    CHECK(maker2.size() == 1);
    CHECK(maker2[0].type == ReportType::Fill);
    CHECK(maker2[0].leaves_qty == 0);
    CHECK(g.engine().book().live_orders() == 0);
}

static void test_engine_rejects_are_forwarded() {
    std::printf("engine-level rejects reach the client with a reason\n");
    OrderGateway g;
    g.open_session(1, 100);

    g.on_new_order(nord(1, 1, 'B', 100, 0));     // zero quantity
    const auto* r = find(g, ReportType::Reject);
    CHECK(r && r->reject == GatewayReject::EngineRejected);
    CHECK(r && r->engine_reason == RejectReason::ZeroQuantity);
    CHECK(r && r->cl_ord_id == 1);               // client's own id, not ours
    g.clear_reports();

    g.on_new_order(nord(1, 2, 'B', PriceBitmap::kBits + 1, 10));
    const auto* r2 = find(g, ReportType::Reject);
    CHECK(r2 && r2->engine_reason == RejectReason::PriceOutOfRange);
}

static void test_open_order_limit() {
    std::printf("per-session open order limit\n");
    OrderGateway::Config cfg;
    cfg.max_open_per_session = 3;
    OrderGateway g(cfg);
    g.open_session(1, 100);

    for (uint64_t i = 1; i <= 3; ++i) g.on_new_order(nord(1, i, 'B', 100 + i, 10));
    CHECK(count(g, ReportType::Reject) == 0);
    CHECK(g.engine().book().live_orders() == 3);
    g.clear_reports();

    g.on_new_order(nord(1, 4, 'B', 99, 10));     // one too many
    CHECK(find(g, ReportType::Reject)->reject == GatewayReject::TooManyOpenOrders);
    CHECK(g.engine().book().live_orders() == 3);
    g.clear_reports();

    // Cancelling frees a slot -- the counter must decrement, not just increment.
    g.on_cancel(xcan(1, 100, 1));
    g.clear_reports();
    g.on_new_order(nord(1, 5, 'B', 99, 10));
    CHECK(count(g, ReportType::Reject) == 0);
    CHECK(g.engine().book().live_orders() == 3);
}

static void test_replace() {
    std::printf("replace\n");
    OrderGateway g;
    g.open_session(1, 100);
    g.on_new_order(nord(1, 1, 'B', 100, 10));
    g.clear_reports();

    ClientReplace rep;
    rep.session = 1; rep.cl_ord_id = 2; rep.orig_cl_ord_id = 1;
    rep.price = 102; rep.qty = 5; rep.ts = 500;
    g.on_replace(rep);

    CHECK(count(g, ReportType::Cancelled) == 1);
    CHECK(count(g, ReportType::Rested) == 1);
    CHECK(g.engine().book().best_bid(0) == 102);
    CHECK(g.engine().book().qty_at(0, 'B', 102) == 5);
    CHECK(g.engine().book().live_orders() == 1);
    // The replacement carries a NEW exchange id: it is a different order with
    // no inherited time priority.
    CHECK(g.exchange_id_for(1, 2) != g.exchange_id_for(1, 1));
    g.clear_reports();

    ClientReplace bad;
    bad.session = 1; bad.cl_ord_id = 3; bad.orig_cl_ord_id = 999;
    bad.price = 100; bad.qty = 5;
    g.on_replace(bad);
    CHECK(find(g, ReportType::Reject)->reject == GatewayReject::UnknownClOrdId);
}

static void test_smp_through_gateway() {
    std::printf("self-match prevention keys on account, not session\n");
    OrderGateway::Config cfg;
    cfg.smp = SmpPolicy::CancelNewest;
    OrderGateway g(cfg);
    // One account, two sessions -- a firm with two connections. SMP must still
    // fire: the account owns the risk, not the connection.
    g.open_session(1, 500);
    g.open_session(2, 500);
    g.open_session(3, 900);   // a different firm

    g.on_new_order(nord(1, 1, 'S', 100, 10));
    g.clear_reports();
    g.on_new_order(nord(2, 1, 'B', 100, 10));   // same account, other session
    CHECK(g.engine().smp_events() == 1);
    CHECK(g.engine().trade_qty() == 0);
    CHECK(count(g, ReportType::SelfMatchPrevented) == 1);
    CHECK(g.engine().book().qty_at(0, 'S', 100) == 10);   // maker survives
    g.clear_reports();

    g.on_new_order(nord(3, 1, 'B', 100, 10));   // different account: trades
    CHECK(g.engine().trade_qty() == 10);
    CHECK(g.engine().smp_events() == 1);
}

static void test_sequence_is_monotonic() {
    std::printf("report sequence is gapless\n");
    OrderGateway g;
    g.open_session(1, 100);
    g.open_session(2, 200);
    g.on_new_order(nord(1, 1, 'S', 100, 10));
    g.on_new_order(nord(2, 1, 'B', 100, 10));
    g.on_cancel(xcan(1, 2, 1));

    uint64_t prev = 0;
    for (const auto& r : g.reports()) {
        CHECK(r.seq == prev + 1);              // no gaps, no duplicates
        prev = r.seq;
    }
    CHECK(prev == g.sequence());
}

// Randomised multi-client flow. The gateway must never let the book diverge
// from what it reports, and must never leak an order it cannot address.
static void test_multi_client_invariants() {
    std::printf("invariants under multi-client flow\n");
    OrderGateway::Config cfg;
    cfg.num_symbols = 2;
    cfg.smp = SmpPolicy::CancelNewest;
    OrderGateway g(cfg);
    constexpr int kSessions = 6;
    for (int i = 1; i <= kSessions; ++i)
        g.open_session(i, 100 + (i % 3));       // 6 sessions across 3 accounts

    std::mt19937 rng(4242);
    std::vector<std::vector<uint64_t>> live(kSessions + 1);
    uint64_t cl = 1;

    for (int i = 0; i < 30000; ++i) {
        const SessionId s = 1 + (rng() % kSessions);
        const int roll = rng() % 100;

        if (roll < 15 && !live[s].empty()) {
            const size_t k = rng() % live[s].size();
            g.on_cancel(xcan(s, cl++, live[s][k]));
            live[s][k] = live[s].back();
            live[s].pop_back();
        } else {
            const uint8_t side = (rng() & 1) ? 'B' : 'S';
            const uint32_t px = 950 + (rng() % 100);
            auto o = nord(s, cl, side, px, 1 + (rng() % 50));
            o.symbol = rng() % 2;
            if (roll >= 94) o.type = OrderType::Market;
            g.on_new_order(o);
            const uint64_t exch = g.exchange_id_for(s, cl);
            if (exch && g.engine().book().has_order(exch)) live[s].push_back(cl);
            ++cl;
        }

        // Every report must name a session that exists and an order we know.
        for (const auto& r : g.reports()) {
            CHECK(r.session >= 1 && r.session <= kSessions);
            if (r.type != ReportType::Reject) CHECK(r.exchange_order_id != 0);
        }
        g.clear_reports();

        for (uint16_t sym = 0; sym < 2; ++sym) {
            CHECK(!g.engine().book().crossed(sym));
            CHECK(g.engine().book().best_bid(sym) ==
                  g.engine().book().best_bid_slow(sym));
        }
        if (g_failures > 5) break;
    }

    CHECK(g.engine().book_anomalies() == 0);
    std::printf("   %llu commands, %llu exchange orders, %llu executions,"
                " %llu resting\n",
                (unsigned long long)cl,
                (unsigned long long)g.orders_accepted(),
                (unsigned long long)g.engine().exec_count(),
                (unsigned long long)g.engine().book().live_orders());
}

// Memory retention. The gateway must remember an order to translate reports
// through it and to reject duplicate client ids -- but those two needs have
// different lifetimes, and remembering everything forever is unbounded growth.
static void test_retention_policies() {
    std::printf("retention policies bound what the gateway remembers\n");

    auto churn = [](OrderGateway& g, int n) {
        // Submit and immediately cancel: every order reaches a terminal state,
        // so nothing should still be working at the end.
        for (int i = 1; i <= n; ++i) {
            g.on_new_order(nord(1, (uint64_t)i, 'B', 100 + (i % 20), 10));
            g.on_cancel(xcan(1, 100000 + (uint64_t)i, (uint64_t)i));
            g.clear_reports();
        }
    };

    {   // KeepForSession: grows with every order ever seen. Correct for
        // duplicate detection, unbounded in memory.
        OrderGateway::Config cfg;
        cfg.retention = Retention::KeepForSession;
        OrderGateway g(cfg);
        g.open_session(1, 10);
        churn(g, 500);
        CHECK(g.engine().book().live_orders() == 0);
        CHECK(g.tracked_orders() == 500);
        CHECK(g.tracked_client_ids() == 500);
        g.clear_reports();
        // And a completed id is still refused, which is the point.
        g.on_new_order(nord(1, 1, 'B', 100, 10));
        CHECK(find(g, ReportType::Reject)->reject == GatewayReject::DuplicateClOrdId);
    }
    {   // EraseOnTerminal: memory tracks working orders, not history.
        OrderGateway::Config cfg;
        cfg.retention = Retention::EraseOnTerminal;
        OrderGateway g(cfg);
        g.open_session(1, 10);
        churn(g, 500);
        CHECK(g.tracked_orders() == 0);
        CHECK(g.tracked_client_ids() == 0);
        g.clear_reports();
        // The documented cost: a finished id can be reused, because the
        // gateway genuinely no longer knows it existed.
        g.on_new_order(nord(1, 1, 'B', 100, 10));
        CHECK(count(g, ReportType::Reject) == 0);
    }
    {   // SplitKeepClientIds: the large map is pruned, uniqueness preserved.
        OrderGateway::Config cfg;
        cfg.retention = Retention::SplitKeepClientIds;
        OrderGateway g(cfg);
        g.open_session(1, 10);
        churn(g, 500);
        CHECK(g.tracked_orders() == 0);          // order state released
        // 500, not 1000: a cancel request carries its own cl_ord_id but never
        // becomes an order, so it is never registered for translation.
        CHECK(g.tracked_client_ids() == 500);    // every order id remembered
        g.clear_reports();
        g.on_new_order(nord(1, 1, 'B', 100, 10));
        CHECK(find(g, ReportType::Reject)->reject == GatewayReject::DuplicateClOrdId);
    }
    {   // Rejected orders must not leak: they are registered before submission,
        // so a rejection that skipped cleanup would accumulate silently.
        OrderGateway::Config cfg;
        cfg.retention = Retention::EraseOnTerminal;
        OrderGateway g(cfg);
        g.open_session(1, 10);
        for (uint64_t i = 1; i <= 200; ++i) {
            g.on_new_order(nord(1, i, 'B', 100, 0));   // zero qty: rejected
            g.clear_reports();
        }
        CHECK(g.tracked_orders() == 0);
    }
    {   // Partial fills stay tracked; only a fully filled order retires.
        OrderGateway::Config cfg;
        cfg.retention = Retention::EraseOnTerminal;
        OrderGateway g(cfg);
        g.open_session(1, 10);
        g.open_session(2, 20);
        g.on_new_order(nord(1, 1, 'S', 100, 10));
        g.clear_reports();
        g.on_new_order(nord(2, 1, 'B', 100, 4));       // maker still working
        CHECK(g.tracked_orders() == 1);
        g.clear_reports();
        g.on_new_order(nord(2, 2, 'B', 100, 6));       // maker now complete
        CHECK(g.tracked_orders() == 0);
        CHECK(g.engine().book().live_orders() == 0);
    }
    {   // Closing a session releases its orders whatever the policy.
        OrderGateway::Config cfg;
        cfg.retention = Retention::KeepForSession;
        OrderGateway g(cfg);
        g.open_session(1, 10);
        for (uint64_t i = 1; i <= 100; ++i) {
            g.on_new_order(nord(1, i, 'B', 100 + (i % 10), 10));
            g.clear_reports();
        }
        CHECK(g.tracked_orders() == 100);
        g.close_session(1);
        CHECK(g.tracked_orders() == 0);
        CHECK(g.tracked_client_ids() == 0);
        CHECK(g.engine().book().live_orders() == 0);
    }
}

int main() {
    std::printf("== order gateway correctness ==\n\n");
    test_sessions();
    test_client_id_namespaces_are_per_session();
    test_ownership();
    test_both_sides_of_a_fill_are_reported();
    test_leaves_quantity();
    test_engine_rejects_are_forwarded();
    test_open_order_limit();
    test_replace();
    test_smp_through_gateway();
    test_sequence_is_monotonic();
    test_retention_policies();
    test_multi_client_invariants();

    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    if (g_failures == 0) std::printf("ALL GATEWAY TESTS PASSED\n");
    return g_failures == 0 ? 0 : 1;
}
