// simulator.hpp — synthetic participants, so the book is worth looking at.
//
// A manually operated terminal generates a few orders a minute. That is not
// enough to demonstrate anything about a matching engine, and a static book
// tells a viewer nothing. So the venue runs simulated participants that quote,
// cancel and cross against each other continuously.
//
// This is NOT the feed generator in feed_gen.hpp. That one fabricates a market
// data stream directly -- it decides that a trade happened. This one submits
// *orders* through the gateway and lets the matching engine decide what trades.
// The distinction is the whole project: one replays somebody else's outcomes,
// the other produces its own.
//
// The simulated flow is deliberately two-sided and mean-reverting rather than
// random: a purely random walk drifts off the price grid and the book empties
// on one side, which looks broken on screen and stops exercising the matcher.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <random>
#include <vector>

#include "md/gateway.hpp"

namespace md {

struct SimConfig {
    uint32_t participants   = 6;      // distinct sessions quoting
    uint32_t rate_per_sec   = 5'000;  // target order rate, 0 = unthrottled
    uint32_t mid            = 32'768; // reference price in ticks
    uint32_t depth_ticks    = 30;     // how far from mid passive orders sit
    uint32_t min_spread     = 2;
    uint32_t max_qty        = 500;
    int      pct_cancel     = 25;     // of all commands
    int      pct_aggressive = 10;     // of new orders, crosses the spread
    // Cap on resting simulated orders. Passive flow accumulates faster than
    // cancellations retire it, so without a cap the book grows without bound:
    // memory climbs, the display fills with depth nobody placed deliberately,
    // and the venue stops resembling a market.
    uint32_t max_resting    = 20'000;
    // Probability (in percent) that a passive order steps one tick further
    // from the touch. Uniform placement across depth_ticks produces a book
    // shaped nothing like a real one: aggressors only ever consume the touch,
    // so it drains depth_ticks times faster than it is replenished, while
    // levels further out are never consumed at all. The result was 465 resting
    // at the touch against 85,813 nine ticks away. A geometric step
    // concentrates quoting near the touch, which is where quoting actually
    // happens.
    uint32_t step_out_pct   = 62;
    uint64_t seed           = 0xC0FFEE;
    uint16_t symbol         = 0;
};

class MarketSimulator {
public:
    // Sessions 1..participants belong to the simulator. The human trader gets
    // a session above that range, so their orders queue against simulated
    // liquidity on equal terms -- same price-time priority, no special case.
    MarketSimulator(OrderGateway& gw, SimConfig cfg)
        : gw_(gw), cfg_(cfg), rng_(cfg.seed), mid_((int32_t)cfg.mid) {
        live_.resize(cfg_.participants + 1);
        for (uint32_t s = 1; s <= cfg_.participants; ++s) {
            gw_.open_session(s, 1000 + s);   // one account each: no self-match
            live_[s].reserve(4096);
        }
    }

    // Submit up to `budget` commands. Returns how many were actually sent.
    // The caller controls pacing, because only the caller knows how much time
    // has passed -- the simulator has no clock of its own.
    uint32_t step(uint32_t budget) {
        uint32_t sent = 0;
        for (uint32_t i = 0; i < budget; ++i) {
            if (!running_) break;
            drift();
            const SessionId s = 1 + uni(cfg_.participants);
            int roll = (int)uni(100);
            // At the cap, retire instead of adding. This is what keeps the
            // simulated book in steady state rather than monotonically growing.
            if (resting_estimate() >= cfg_.max_resting && !live_[s].empty())
                roll = 0;

            if (roll < cfg_.pct_cancel && !live_[s].empty()) {
                const size_t k = pick_to_cancel(s);
                ClientCancel c;
                c.session = s;
                c.cl_ord_id = ++cl_;
                c.orig_cl_ord_id = live_[s][k];
                c.ts = ++clock_;
                gw_.on_cancel(c);
                live_[s][k] = live_[s].back();
                live_[s].pop_back();
            } else {
                const bool buy = rng_() & 1;
                const bool aggressive = (int)uni(100) < cfg_.pct_aggressive;
                ClientNewOrder o;
                o.session   = s;
                o.cl_ord_id = ++cl_;
                o.ts        = ++clock_;
                o.symbol    = cfg_.symbol;
                o.side      = buy ? 'B' : 'S';
                o.qty       = 1 + uni(cfg_.max_qty);
                o.type      = OrderType::Limit;

                if (aggressive) {
                    // Reach across the spread at the current touch, so it
                    // trades rather than resting. Using the live book rather
                    // than the model mid keeps it marketable even after drift.
                    const int32_t opp = buy ? gw_.engine().book().best_ask(cfg_.symbol)
                                            : gw_.engine().book().best_bid(cfg_.symbol);
                    if (opp < 0) continue;             // nothing to hit
                    o.price = (uint32_t)opp;
                } else {
                    const uint32_t off = passive_offset();
                    int32_t px = buy ? mid_ - (int32_t)off : mid_ + (int32_t)off;
                    px = std::max(1, std::min(64000, px));
                    o.price = (uint32_t)px;
                }

                gw_.on_new_order(o);
                // Only track it if it actually rested; an order that filled on
                // arrival has nothing to cancel later.
                const uint64_t exch = gw_.exchange_id_for(s, o.cl_ord_id);
                if (exch && gw_.engine().book().has_order(exch))
                    live_[s].push_back(o.cl_ord_id);
            }
            ++sent;
            ++commands_;
        }
        return sent;
    }

    // Seed an initial two-sided book so the terminal has something to show the
    // moment it connects, rather than filling in over the first few seconds.
    void prime(uint32_t levels_per_side = 20, uint32_t orders_per_level = 2) {
        for (uint32_t l = 0; l < levels_per_side; ++l) {
            for (uint32_t k = 0; k < orders_per_level; ++k) {
                for (const bool buy : {true, false}) {
                    ClientNewOrder o;
                    o.session   = 1 + uni(cfg_.participants);
                    o.cl_ord_id = ++cl_;
                    o.ts        = ++clock_;
                    o.symbol    = cfg_.symbol;
                    o.side      = buy ? 'B' : 'S';
                    o.qty       = 1 + uni(cfg_.max_qty);
                    o.type      = OrderType::Limit;
                    const uint32_t off = cfg_.min_spread / 2 + l;
                    o.price = buy ? (uint32_t)(mid_ - (int32_t)off)
                                  : (uint32_t)(mid_ + (int32_t)off);
                    gw_.on_new_order(o);
                    const uint64_t exch = gw_.exchange_id_for(o.session, o.cl_ord_id);
                    if (exch && gw_.engine().book().has_order(exch))
                        live_[o.session].push_back(o.cl_ord_id);
                }
            }
        }
    }

    // Pull every simulated order. Used by reset, so the operator gets a clean
    // book without restarting the process.
    void withdraw_all() {
        for (SessionId s = 1; s <= cfg_.participants; ++s) {
            for (uint64_t cl : live_[s]) {
                ClientCancel c;
                c.session = s; c.cl_ord_id = ++cl_; c.orig_cl_ord_id = cl;
                c.ts = ++clock_;
                gw_.on_cancel(c);
            }
            live_[s].clear();
        }
    }

    void     set_running(bool r) noexcept { running_ = r; }
    bool     running()     const noexcept { return running_; }
    void     set_rate(uint32_t r) noexcept { cfg_.rate_per_sec = r; }
    uint32_t rate()        const noexcept { return cfg_.rate_per_sec; }
    uint64_t commands()    const noexcept { return commands_; }
    int32_t  model_mid()   const noexcept { return mid_; }
    uint32_t participants() const noexcept { return cfg_.participants; }

private:
    uint32_t uni(uint32_t n) { return n ? (uint32_t)(rng_() % n) : 0; }

    // Geometric: most orders land at or near the touch, a few reach deeper.
    uint32_t passive_offset() {
        uint32_t off = cfg_.min_spread / 2;
        while (off < cfg_.depth_ticks && uni(100) < cfg_.step_out_pct) ++off;
        return off;
    }

    // Tournament selection: sample a few of this participant's live orders and
    // cancel whichever sits furthest from the mid. Uniform cancellation retires
    // touch and deep orders at the same rate, so stale depth accumulates
    // forever; a market maker pulls the quote that is least likely to trade.
    size_t pick_to_cancel(SessionId s) {
        const auto& v = live_[s];
        size_t best = uni((uint32_t)v.size());
        int32_t best_dist = -1;
        for (int t = 0; t < 4; ++t) {
            const size_t cand = uni((uint32_t)v.size());
            const uint64_t exch = gw_.exchange_id_for(s, v[cand]);
            if (!exch) continue;
            const auto info = gw_.engine().book().order_info(exch);
            if (!info.valid) continue;
            const int32_t dist = std::abs((int32_t)info.price - mid_);
            if (dist > best_dist) { best_dist = dist; best = cand; }
        }
        return best;
    }

    // Orders this simulator believes are still working. Approximate -- some
    // will have been filled since -- but cheap, and the cap only needs to be
    // roughly right.
    uint32_t resting_estimate() const {
        size_t n = 0;
        for (const auto& v : live_) n += v.size();
        return (uint32_t)n;
    }

    // Mean-reverting random walk. Without the pull term the mid wanders off
    // and one side of the book empties; without any drift the display is
    // static and nothing interesting ever crosses.
    void drift() {
        if ((++tick_ & 255) != 0) return;
        const int32_t step = (int32_t)uni(3) - 1;
        const int32_t pull = ((int32_t)cfg_.mid - mid_) / 16;
        mid_ = std::max(1000, std::min(64000, mid_ + step + pull));
    }

    OrderGateway&                       gw_;
    SimConfig                           cfg_;
    std::mt19937_64                     rng_;
    std::vector<std::vector<uint64_t>>  live_;
    int32_t  mid_;
    uint64_t cl_       = 0;
    uint64_t clock_    = 0;
    uint64_t commands_ = 0;
    uint64_t tick_     = 0;
    bool     running_  = true;
};

}  // namespace md
