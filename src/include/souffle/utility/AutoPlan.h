/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file AutoPlan.h
 *
 * Run-time plan choice of compiled programs (souffle --autoplan; docs/autoplan.md).
 *
 * A semi-naive rule version with a delta-first variant has two plans: S (static: SIPS or .plan
 * order) and F (the delta D outermost). Per round, its Site picks one from the measured costs of
 * earlier rounds. The cost of a round is the thread time of the plan's parallel outer loop
 * (souffle::LoopCost, filled by SplittingLoop), at least its longest range times the team size.
 * Per plan, cost = a + b |D| is fitted by least squares with forgetting. The site starts from
 * the static rule (F iff |D| <= limit) and leaves it only when the other plan is predicted
 * cheaper by a margin; failed overrides back off exponentially.
 *
 * Env: SOUFFLE_AUTOPLAN=0 (static rule), =alt (F whenever it exists), default/1 (choose);
 *      SOUFFLE_AUTOPLAN_REPORT=1 (per-site report to stderr at exit).
 *
 ***********************************************************************/

#pragma once

#include "souffle/utility/ParallelUtil.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#ifdef _OPENMP
#include <omp.h>
#endif

namespace souffle::autoplan {

enum class Mode { Choose, Static, AlwaysDeltaFirst };

inline Mode mode() {
    static const Mode m = [] {
        const char* e = std::getenv("SOUFFLE_AUTOPLAN");
        if (e == nullptr) return Mode::Choose;
        if (std::strcmp(e, "0") == 0) return Mode::Static;
        if (std::strcmp(e, "alt") == 0) return Mode::AlwaysDeltaFirst;
        return Mode::Choose;
    }();
    return m;
}

/** Cost of a plan in |D|: least squares with exponential forgetting */
class CostModel {
public:
    void add(double d, double c) {
        s0 = forget * s0 + 1;
        s1 = forget * s1 + d;
        s2 = forget * s2 + d * d;
        t0 = forget * t0 + c;
        t1 = forget * t1 + d * c;
        n++;
        dmax = std::max(dmax, d);
        if (d > 0) {
            maxPerTuple = std::max(maxPerTuple, c / d);
        }
    }

    bool empty() const {
        return n == 0;
    }
    std::uint64_t count() const {
        return n;
    }

    /**
     * Predicted cost at d. Without enough spread in the d values seen, the cost is taken as
     * constant (constantShape) or as proportional to d; the same forms replace a fit with a
     * negative slope (constant) or a negative intercept (proportional).
     */
    double predict(double d, bool constantShape) const {
        const double md = s1 / s0;
        const double mt = t0 / s0;
        const double var = s2 / s0 - md * md;
        auto proportional = [&]() { return s2 > 0 ? t1 / s2 * d : mt; };
        if (var > 0.01 * md * md && var > 0) {
            const double b = (t1 / s0 - md * mt) / var;
            const double a = mt - b * md;
            if (b < 0) return mt;
            if (a < 0) return proportional();
            return a + b * d;
        }
        return constantShape ? mt : proportional();
    }

    double maxD() const {
        return dmax;
    }
    double worstPerTuple() const {
        return maxPerTuple;
    }

private:
    static constexpr double forget = 0.8;
    double s0 = 0, s1 = 0, s2 = 0, t0 = 0, t1 = 0;
    double dmax = 0, maxPerTuple = 0;
    std::uint64_t n = 0;
};

/** Chooser of one rule version */
class Site {
public:
    Site(std::size_t id, const char* label, std::size_t limit) : id(id), label(label), limit(limit) {}

    /**
     * Where the outer loop of plan F (true) or S (false) adds its cost; nullptr (no timing at all)
     * in rounds where the site is settled (see `settle`) and outside the choosing mode.
     */
    LoopCost* sink(bool deltaFirstPlan) {
        return timeThis ? &cost[deltaFirstPlan ? 1 : 0] : nullptr;
    }

    /**
     * Whether plan F runs in round `round` of the enclosing loop, with d tuples in the delta.
     * The first call of a round folds in the costs of the previous round and decides; later
     * calls of the same round return the same answer.
     */
    bool deltaFirst(std::uint64_t round, std::size_t d, std::size_t outer) {
        const Mode m = mode();
        if (m == Mode::Static) {
            timeThis = false;
            return d <= limit;
        }
        if (m == Mode::AlwaysDeltaFirst) {
            timeThis = false;
            return true;
        }
        std::lock_guard<std::mutex> lock(mutex);
        if (decided && round == lastRound) {
            return lastF;
        }
        fold();
        decided = true;
        lastRound = round;
        lastD = static_cast<double>(d);
        const bool def = d <= limit;
        bool f = def;
        override = false;
        stayRound = false;
        predS = predF = 0;
        if (cooldown > 0) {
            cooldown--;
        } else if (!model[0].empty() && !model[1].empty()) {
            const double dd = lastD;
            const double pS = model[0].predict(dd, true);
            double pF = model[1].predict(dd, false);
            if (dd > growth * model[1].maxD()) {
                pF = std::max(pF, 2 * model[1].worstPerTuple() * dd);
            }
            const double pDef = def ? pF : pS;
            const double pOther = def ? pS : pF;
            predS = pS;
            predF = pF;
            const bool stay = lastOverride && lastDefault == def;
            // rounds whose default costs under minStakes per thread are left alone: their gain is
            // too small to pay for one wrong round, and their measured cost is mostly noise
            const bool stakes = pDef >= minStakesNs * team();
            const bool take = stakes && (stay ? pOther <= pDef
                                              : pOther * (1 + margin) < pDef && pDef - pOther >= minGainNs * team());
            if (take) {
                f = !def;
                override = true;
                stayRound = stay;
                predDefault = pDef;
                overrides++;
            }
        } else if (model[1].empty() && !explored && !def && model[0].count() >= 1) {
            // F was never measured (every delta was above the limit). Try it once, in a round
            // where it probes at most 1/8 as many outer tuples as S and S costs enough to matter;
            // from then on the measured costs decide (a failed trial backs off like any override).
            const double pS = model[0].predict(lastD, true);
            if (static_cast<double>(d) * exploreRatio <= static_cast<double>(outer) && pS >= minStakesNs * team()) {
                f = true;
                override = true;
                predDefault = pS;
                explored = true;
                overrides++;
                trials++;
            }
        }
        lastOverride = override;
        lastDefault = def;
        lastF = f;
        rounds[f ? 1 : 0]++;
        settle(def, f);
        return f;
    }

    /**
     * Whether this round's plan is timed. A round needs no new measurement when its outcome is
     * clear: the other plan has no data and no trial was taken (nothing to compare with), or both
     * plans are modelled, the plan that runs is predicted at least `apart` times cheaper, and its
     * model covers this delta size (no extrapolation). A site that stays clear is re-measured every
     * 2^k rounds (k grows by one per clear re-check, up to maxQuietLog); any unclear round resets k.
     * Trials, new overrides and rounds outside a model's range are always timed.
     */
    void settle(bool def, bool f) {
        const CostModel& run = model[f ? 1 : 0];
        const CostModel& other = model[f ? 0 : 1];
        bool clear = false;
        if (run.count() >= 2 && !(override && !stayRound)) {
            if (other.empty()) {
                clear = !override;
            } else if (lastD <= run.maxD()) {
                const double pRun = f ? predF : predS;
                const double pOther = f ? predS : predF;
                clear = pRun > 0 && pOther >= apart * pRun;
            }
        }
        (void)def;
        if (!clear) {
            quietLog = 0;
            untilCheck = 0;
            timeThis = true;
        } else if (untilCheck == 0) {
            timeThis = true;
            untilCheck = std::uint64_t(1) << quietLog;
            quietLog = std::min<std::uint64_t>(quietLog + 1, maxQuietLog);
        } else {
            untilCheck--;
            timeThis = false;
            quietRounds++;
        }
    }

    void report(std::FILE* out) const {
        std::fprintf(out, "autoplan site %zu\t%s\tlimit %zu\trounds S %llu F %llu\toverrides %llu (trial %llu) failed %llu untimed %llu\t"
                          "cost ms S %.3f F %.3f\n",
                id, label.c_str(), limit, (unsigned long long)rounds[0], (unsigned long long)rounds[1],
                (unsigned long long)overrides, (unsigned long long)trials, (unsigned long long)failures,
                (unsigned long long)quietRounds,
                spent[0] / 1e6, spent[1] / 1e6);
    }

    std::uint64_t untimedRounds() const {
        return quietRounds;
    }
    std::uint64_t roundCount() const {
        return rounds[0] + rounds[1];
    }

    std::uint64_t overrideCount() const {
        return overrides;
    }
    std::uint64_t failureCount() const {
        return failures;
    }
    double spentNs() const {
        return spent[0] + spent[1];
    }

private:
    static constexpr double margin = 0.2;      // enter an override only if 20% cheaper
    static constexpr double minGainNs = 1e4;   // ... and at least 10 us per thread of the team
    static constexpr double minStakesNs = 1e6; // no override where the default costs < 1 ms per thread
    static constexpr double apart = 2.0;       // plans this far apart need no re-measuring each round
    static constexpr std::uint64_t maxQuietLog = 10;
    static constexpr double growth = 4;        // trust F's model up to 4x its largest measured delta
    static constexpr int maxBackoffLog = 10;   // failed override: default for up to 1024 rounds
    static constexpr double exploreRatio = 8;  // one trial of a never-measured F (after one S round): |D| <= |outer of S| / 8

    static double team() {
#ifdef _OPENMP
        return static_cast<double>(omp_get_max_threads());
#else
        return 1;
#endif
    }

    /** Takes the costs of the plan(s) that ran since the last decision into their models */
    void fold() {
        if (!decided) return;
        for (int p = 0; p < 2; p++) {
            const std::uint64_t r = cost[p].ranges.exchange(0, std::memory_order_relaxed);
            const std::uint64_t ns = cost[p].ns.exchange(0, std::memory_order_relaxed);
            const std::uint64_t mx = cost[p].maxRangeNs.exchange(0, std::memory_order_relaxed);
            if (r == 0) continue;
            const double c = std::max(static_cast<double>(ns), static_cast<double>(mx) * team());
            model[p].add(lastD, c);
            spent[p] += c;
            if (lastOverride && p == (lastF ? 1 : 0) && c > predDefault * (1 + margin)) {
                failures++;
                cooldown = std::uint64_t(1) << std::min<std::uint64_t>(failures, maxBackoffLog);
            }
        }
    }

    const std::size_t id;
    const std::string label;
    const std::size_t limit;
    LoopCost cost[2];
    CostModel model[2];
    std::mutex mutex;
    bool decided = false;
    std::uint64_t lastRound = 0;
    double lastD = 0;
    bool lastF = false;
    bool lastDefault = false;
    bool lastOverride = false;
    bool override = false;
    bool stayRound = false;     // this round continues an override of the last round
    bool timeThis = true;       // this round's plan is timed (sink() non-null)
    double predS = 0, predF = 0;
    std::uint64_t quietLog = 0, untilCheck = 0, quietRounds = 0;
    double predDefault = 0;
    std::uint64_t cooldown = 0;
    std::uint64_t rounds[2] = {0, 0};
    std::uint64_t overrides = 0;
    std::uint64_t failures = 0;
    std::uint64_t trials = 0;
    bool explored = false;
    double spent[2] = {0, 0};
};

namespace detail {
struct Registry {
    std::mutex mutex;
    std::vector<std::unique_ptr<Site>> sites;
};
inline Registry& registry() {
    static Registry r;
    return r;
}
inline void report() {
    auto& reg = registry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    std::vector<const Site*> used;
    std::uint64_t ov = 0, fl = 0, qr = 0, rr = 0;
    std::size_t live = 0;
    const char* e = std::getenv("SOUFFLE_AUTOPLAN_REPORT");
    const bool all = e != nullptr && e[0] == '2';
    for (const auto& s : reg.sites) {
        if (s == nullptr) continue;
        live++;
        ov += s->overrideCount();
        fl += s->failureCount();
        qr += s->untimedRounds();
        rr += s->roundCount();
        if (s->overrideCount() > 0 || all) used.push_back(s.get());
    }
    std::sort(used.begin(), used.end(), [](const Site* a, const Site* b) { return a->spentNs() > b->spentNs(); });
    std::fprintf(stderr, "autoplan: %zu sites, %zu with overrides, %llu overrides, %llu failed, %llu of %llu site-rounds untimed\n",
            live, used.size(), (unsigned long long)ov, (unsigned long long)fl, (unsigned long long)qr,
            (unsigned long long)rr);
    for (const Site* s : used) {
        s->report(stderr);
    }
}
}  // namespace detail

/** The chooser site with number id (created on first use) */
inline Site& site(std::size_t id, const char* label, std::size_t limit) {
    auto& reg = detail::registry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    if (reg.sites.empty()) {
        const char* e = std::getenv("SOUFFLE_AUTOPLAN_REPORT");
        if (e != nullptr && (e[0] == '1' || e[0] == '2')) {
            std::atexit(detail::report);
        }
    }
    if (id >= reg.sites.size()) {
        reg.sites.resize(id + 1);
    }
    if (reg.sites[id] == nullptr) {
        reg.sites[id] = std::make_unique<Site>(id, label, limit);
    }
    return *reg.sites[id];
}

}  // namespace souffle::autoplan
