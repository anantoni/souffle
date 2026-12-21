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
 *      SOUFFLE_AUTOPLAN_REPORT=1 (per-site report to stderr at exit);
 *      SOUFFLE_AUTOPLAN_BS_IDLE=1 (batch skip counts the query of the plan not chosen; see counts()).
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
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#ifdef _OPENMP
#include <omp.h>
#endif

namespace souffle::autoplan {

enum class Mode { Choose, Static, AlwaysDeltaFirst };

/** SOUFFLE_AUTOPLAN_REPORT=3: also one line per decision and per measured round (diagnosis) */
inline bool trace() {
    static const bool t = [] {
        const char* e = std::getenv("SOUFFLE_AUTOPLAN_REPORT");
        return e != nullptr && e[0] == '3';
    }();
    return t;
}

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
            if (b >= 0) {
                return a < 0 ? proportional() : a + b * d;
            }
            // a negative slope is noise around a cost that does not grow with d: fall back to the
            // shape of the plan (constant for S; proportional for F, whose cost goes to zero with
            // its delta, so a few costly large-delta rounds do not make F look costly at d = 10)
        }
        return constantShape ? mt : proportional();
    }

    /**
     * Pessimistic cost at d far above the measured deltas: the fitted per-round cost (intercept)
     * plus k x the fitted per-tuple cost (slope). Without a usable fit: k x proportional. Unlike
     * k x the worst cost per tuple, this does not multiply the fixed cost of a round (which
     * dominates rounds of a few tuples) by d.
     */
    double upper(double d, double k) const {
        const double md = s1 / s0;
        const double mt = t0 / s0;
        const double var = s2 / s0 - md * md;
        const double prop = s2 > 0 ? t1 / s2 : (dmax > 0 ? mt / dmax : mt);
        if (var > 0.01 * md * md && var > 0) {
            const double b = (t1 / s0 - md * mt) / var;
            const double a = mt - b * md;
            if (b > 0) {
                return std::max(a, 0.0) + k * b * d;
            }
        }
        return k * prop * d;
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

/**
 * SOUFFLE_AUTOPLAN_FORCEF=id,id,... (diagnosis): these sites always run plan F (timed as usual),
 * so their measured cost can be compared with the chooser's on the same program
 */
inline bool forcedF(std::size_t id) {
    static const std::vector<std::size_t> ids = [] {
        std::vector<std::size_t> v;
        const char* e = std::getenv("SOUFFLE_AUTOPLAN_FORCEF");
        if (e == nullptr) return v;
        std::string s(e);
        std::size_t pos = 0;
        while (pos < s.size()) {
            std::size_t c = s.find(',', pos);
            if (c == std::string::npos) c = s.size();
            if (c > pos) v.push_back(std::stoul(s.substr(pos, c - pos)));
            pos = c + 1;
        }
        return v;
    }();
    return std::find(ids.begin(), ids.end(), id) != ids.end();
}

/**
 * SOUFFLE_AUTOPLAN_NOWINDOW=id,id,... (diagnosis): at these sites the probe of F inside the
 * (2x, 4x] window of its largest measured delta runs only once, as if the deltas had jumped past
 * the window after that (reproduces the lock-in of F's model at small deltas on demand)
 */
inline bool noWindow(std::size_t id) {
    static const std::vector<std::size_t> ids = [] {
        std::vector<std::size_t> v;
        const char* e = std::getenv("SOUFFLE_AUTOPLAN_NOWINDOW");
        if (e == nullptr) return v;
        std::string s(e);
        std::size_t pos = 0;
        while (pos < s.size()) {
            std::size_t c = s.find(',', pos);
            if (c == std::string::npos) c = s.size();
            if (c > pos) v.push_back(std::stoul(s.substr(pos, c - pos)));
            pos = c + 1;
        }
        return v;
    }();
    return std::find(ids.begin(), ids.end(), id) != ids.end();
}

/** Chooser of one rule version */
class Site {
public:
    Site(std::size_t id, const char* label, std::size_t limit) : id(id), label(label), limit(limit) {}

    /** Where the outer loop of plan F (true) or S (false) adds its cost */
    LoopCost* sink(bool deltaFirstPlan) {
        return mode() == Mode::Choose ? &cost[deltaFirstPlan ? 1 : 0] : nullptr;
    }

    /**
     * Whether plan F runs in round `round` of the enclosing loop, with d tuples in the delta.
     * The first call of a round folds in the costs of the previous round and decides; later
     * calls of the same round return the same answer.
     */
    bool deltaFirst(std::uint64_t round, std::size_t d, std::size_t outer) {
        const Mode m = mode();
        if (m == Mode::Static) return d <= limit;
        if (m == Mode::AlwaysDeltaFirst) return true;
        std::lock_guard<std::mutex> lock(mutex);
        if (decided && round == lastRound) {
            return lastF;
        }
        fold();
        decided = true;
        lastRound = round;
        lastD = static_cast<double>(d);
        lastOuter = static_cast<double>(outer);
        // the default is the memfix size rule, except that above the limit a site whose F has
        // won its last overrides there runs F by default (the incumbent): a failed override or a
        // cool-down then falls back to the plan that has been running, not to S's full scan of a
        // relation that has grown since S last ran
        const bool def = d <= limit || incumbentF;
        bool f = def;
        override = false;
        probe = false;
        double predS = 0, predF = 0;    // for the trace only
        if (forcedF(id)) {
            // diagnosis (SOUFFLE_AUTOPLAN_FORCEF): this site always runs F, still timed
            f = true;
        } else if (cooldown > 0) {
            cooldown--;
        } else if (!model[0].empty() && !model[1].empty()) {
            const double dd = lastD;
            // S scans its outer relation: when that relation has grown since S last ran, S's
            // cost has grown with it (its model in |D| alone is stale while F runs)
            double pS = model[0].predict(dd, true);
            if (sOuter > 0) {
                pS *= std::max(1.0, lastOuter / sOuter);
            }
            // F beyond growth x its largest measured delta: pessimistic. Up to reach x, intercept
            // + 2 x slope of its fit; farther, 2 x the worst cost per tuple ever seen.
            double pF = model[1].predict(dd, false);
            if (dd <= static_cast<double>(limit) && !lowF.empty()) {
                // at or below the limit F is predicted from its rounds there only: a fit over all
                // of F's rounds is pulled up by its large-delta rounds (overrides and incumbent
                // rounds above the limit) and gives a fixed cost per round of tens of ms where F
                // costs well under 1 ms, which made S overrides at small deltas look worth taking
                pF = lowF.predict(dd, false);
            } else if (dd > growth * model[1].maxD()) {
                pF = std::max(pF, dd <= reach * model[1].maxD() ? model[1].upper(dd, 2)
                                                                : 2 * model[1].worstPerTuple() * dd);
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
                predDefault = pDef;
                predChosen = pOther;
                overrides++;
            } else if (!def && dd > 2 * std::max(model[1].maxD(), probedD) &&
                       ((!(noWindow(id) && probes >= 1) && dd <= growth * model[1].maxD() && pF <= minStakesNs * team()) ||
                        (dd > growth * model[1].maxD() && pS >= minStakesNs * team() &&
                         dd * exploreRatio <= lastOuter))) {
                // catch-up probe: the deltas grew past growth x F's largest measured delta before a
                // probe ran, so F is predicted pessimistically and would never run again while S's
                // cost grows with its outer relation (spring 2objH: one site ran S for 420 rounds,
                // 282 s, where F costs 65 s). Probe when S costs more than the stakes and F starts
                // from at most 1/8 as many tuples as S scans (as the first trial of an unmeasured F).
                // F's fit is no guide here: it comes from rounds of a few tuples, whose cost is
                // mostly fixed, and overstates F's cost per tuple ~10x. The probe moves F's largest
                // measured delta up, so the next catch-up needs 4x more delta again.
                // probe (first form): while F is cheap in absolute terms (predicted under the stakes), run it once
                // at each doubling of its largest measured delta, so that when S becomes costly F is
                // predicted from nearby deltas, not from deltas of a few tuples whose cost is mostly
                // a fixed per-round cost. At most log2(max |D|) probes per site, each under the
                // stakes; a probe is not an override (no failure, no back-off if F was worse).
                f = true;
                probe = true;
                probedD = dd;
                probes++;
            }
        } else if (model[1].empty() && !explored && !def && model[0].count() >= 1) {
            // F was never measured (every delta was above the limit). Try it once, in a round
            // where it probes at most 1/8 as many outer tuples as S and S costs enough to matter;
            // from then on the measured costs decide (a failed trial backs off like any override).
            // The trial also needs one of two stronger signs that it is cheap if F is bad:
            // - the delta has fallen to 1/trialShrink of the largest delta S was measured at (F's
            //   cost follows its delta; andersen: 4M -> 819k in round 2), or
            // - |D| <= |outer| / sureRatio: F starts from 64x fewer tuples than S scans (netflix:
            //   16k delta tuples vs a 100M-tuple outer relation, deltas still growing).
            // FlowLog cvc5 has neither at 423k tuples (outer 4.3M, deltas 688k, 721k, 423k), where
            // F costs 2x S per round; its trial now waits for a delta of a few hundred.
            const double pS = model[0].predict(lastD, true);
            const double dd = static_cast<double>(d);
            const double od = static_cast<double>(outer);
            if (dd * exploreRatio <= od && (dd * trialShrink <= model[0].maxD() || dd * sureRatio <= od) &&
                    pS >= minStakesNs * team()) {
                f = true;
                override = true;
                predDefault = pS;
                predChosen = std::numeric_limits<double>::infinity();
                explored = true;
                overrides++;
                trials++;
            }
        }
        lastOverride = override;
        lastDefault = def;
        lastF = f;
        rounds[f ? 1 : 0]++;
        if (trace()) {
            std::fprintf(stderr, "aptrace %zu r%llu d%zu o%zu def%d f%d ov%d pr%d pS %.0f pF %.0f nS %llu nF %llu maxDF %.0f cd %llu\n",
                    id, (unsigned long long)round, d, outer, (int)def, (int)f, (int)override, (int)probe, predS, predF,
                    (unsigned long long)model[0].count(), (unsigned long long)model[1].count(), model[1].maxD(),
                    (unsigned long long)cooldown);
        }
        return f;
    }

    /**
     * Whether the batch-skip bookkeeping (Rule::endQuery) of the query of plan F (true) or S (false)
     * counts in round `round`. A batch-skip rule judges in queries: its probe window, its decay of the
     * recent skip share and its re-probe wait all advance once per query. The query of the plan not
     * chosen in a round does not run, so ending it as a query fed the rule an empty "skipping" query
     * per round: on Doop lucene 2typeH the windows of VarPointsTo <- OptArgAssign shifted by the 70 S
     * rounds of its site, so the rule sat in a back-off exactly in the rounds where it skips 75-85%
     * (+29 s CPU, +10%). Now a round counts for the chosen plan only; in a round with no decision (an
     * empty relation short-circuited the test) for F only, as a program with F as its only plan would.
     * SOUFFLE_AUTOPLAN_BS_IDLE=1 (or SOUFFLE_AUTOPLAN=0/alt): every round counts for both (the old way).
     */
    bool counts(bool deltaFirstPlan, std::uint64_t round) {
        if (mode() != Mode::Choose || idleQueriesCount()) return true;
        std::lock_guard<std::mutex> lock(mutex);
        if (decided && round == lastRound) return lastF == deltaFirstPlan;
        return deltaFirstPlan;
    }

    /** SOUFFLE_AUTOPLAN_BS_IDLE=1: the query of the plan not chosen still counts for batch skip */
    static bool idleQueriesCount() {
        static const bool b = [] {
            const char* e = std::getenv("SOUFFLE_AUTOPLAN_BS_IDLE");
            return e != nullptr && std::strcmp(e, "0") != 0;
        }();
        return b;
    }

    void report(std::FILE* out) const {
        std::fprintf(out, "autoplan site %zu\t%s\tlimit %zu\trounds S %llu F %llu\toverrides %llu (trial %llu) failed %llu probes %llu\t"
                          "cost ms S %.3f F %.3f\n",
                id, label.c_str(), limit, (unsigned long long)rounds[0], (unsigned long long)rounds[1],
                (unsigned long long)overrides, (unsigned long long)trials, (unsigned long long)failures, (unsigned long long)probes,
                spent[0] / 1e6, spent[1] / 1e6);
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
    /** Rounds that ran plan S and plan F so far (live stats sampler; takes the site lock) */
    void roundCounts(std::uint64_t& s, std::uint64_t& f) {
        std::lock_guard<std::mutex> lock(mutex);
        s = rounds[0];
        f = rounds[1];
    }

private:
    static constexpr double margin = 0.2;      // enter an override only if 20% cheaper
    static constexpr double minGainNs = 1e4;   // ... and at least 10 us per thread of the team
    static constexpr double minStakesNs = 1e6; // no override where the default costs < 1 ms per thread
    static constexpr double growth = 4;        // trust F's model up to 4x its largest measured delta
    static constexpr double reach = 64;        // ... and its intercept + 2 x slope up to 64x
    static constexpr std::uint64_t incumbentWins = 4; // overrides in a row that make their plan the default above the limit
    static constexpr int maxBackoffLog = 10;   // failed override: default for up to 1024 rounds
    static constexpr double exploreRatio = 8;  // one trial of a never-measured F (after one S round): |D| <= |outer of S| / 8
    static constexpr double trialShrink = 4;   // ... and |D| <= 1/4 of the largest delta S was measured at
    static constexpr double sureRatio = 64;    // ... or |D| <= |outer of S| / 64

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
            // only the plan chosen last round ran; a cost recorded by the other plan is the empty run
            // of a loop that times its whole region (batch-skip and alone forms): a few us at any
            // |D|. Folding it made that plan look free at large deltas (Doop: overrides that failed)
            if (p != (lastF ? 1 : 0)) {
                if (trace()) {
                    std::fprintf(stderr, "apjunk %zu p%d d%.0f cost %llu\n", id, p, lastD, (unsigned long long)ns);
                }
                continue;
            }
            const double c = std::max(static_cast<double>(ns), static_cast<double>(mx) * team());
            model[p].add(lastD, c);
            if (p == 1 && lastD <= static_cast<double>(limit)) lowF.add(lastD, c);
            if (p == 0) sOuter = lastOuter;
            spent[p] += c;
            if (trace()) {
                std::fprintf(stderr, "apfold %zu p%d d%.0f cost %.0f ranges %llu\n", id, p, lastD, c, (unsigned long long)r);
            }
            // a failed override: the chosen plan cost more than the default was predicted to, by the
            // margin; or by any amount when the chosen plan's own prediction was off by more than
            // 2x (its model has stopped describing it, e.g. F's cost per delta tuple rising with
            // the relations it probes, so its next prediction is no better)
            const bool failed = lastOverride && (c > predDefault * (1 + margin) || (c > predDefault && c > 2 * predChosen));
            if (failed) {
                failures++;
                cooldown = std::uint64_t(1) << std::min<std::uint64_t>(failures, maxBackoffLog);
            }
            // incumbent above the limit: F after incumbentWins successful overrides to F there in a
            // row; back to the size rule after a failed F override or incumbentWins successful
            // overrides to S there in a row
            if (lastOverride && lastD > static_cast<double>(limit)) {
                if (failed) {
                    wins = 0;
                    if (lastF) incumbentF = false;
                } else {
                    if (wins == 0 || winsF != lastF) {
                        wins = 0;
                        winsF = lastF;
                    }
                    if (++wins >= incumbentWins) {
                        incumbentF = lastF;
                        wins = 0;
                    }
                }
            }
        }
    }

    const std::size_t id;
    const std::string label;
    const std::size_t limit;
    LoopCost cost[2];
    CostModel model[2];
    CostModel lowF;  // F's rounds with |D| <= limit only
    std::mutex mutex;
    bool decided = false;
    std::uint64_t lastRound = 0;
    double lastD = 0;
    bool lastF = false;
    bool lastDefault = false;
    bool lastOverride = false;
    bool override = false;
    double predDefault = 0;
    double predChosen = 0;
    std::uint64_t cooldown = 0;
    std::uint64_t rounds[2] = {0, 0};
    std::uint64_t overrides = 0;
    std::uint64_t failures = 0;
    bool incumbentF = false;     // above the limit, F is the default (see deltaFirst)
    std::uint64_t wins = 0;      // successful overrides above the limit in a row
    bool winsF = false;          // ... to F (true) or to S
    std::uint64_t trials = 0;
    bool explored = false;
    bool probe = false;
    double probedD = 0;
    double lastOuter = 0;
    double sOuter = 0;
    std::uint64_t probes = 0;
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
    std::uint64_t ov = 0, fl = 0;
    std::size_t live = 0;
    const char* e = std::getenv("SOUFFLE_AUTOPLAN_REPORT");
    const bool all = e != nullptr && e[0] == '2';
    for (const auto& s : reg.sites) {
        if (s == nullptr) continue;
        live++;
        ov += s->overrideCount();
        fl += s->failureCount();
        if (s->overrideCount() > 0 || all) used.push_back(s.get());
    }
    std::sort(used.begin(), used.end(), [](const Site* a, const Site* b) { return a->spentNs() > b->spentNs(); });
    std::fprintf(stderr, "autoplan: %zu sites, %zu with overrides, %llu overrides, %llu failed\n",
            live, used.size(), (unsigned long long)ov, (unsigned long long)fl);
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
        if (e != nullptr && (e[0] == '1' || e[0] == '2' || e[0] == '3')) {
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
