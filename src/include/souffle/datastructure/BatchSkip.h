/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026 The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file BatchSkip.h
 *
 * Run-time state of "batch skip" for compiled programs (docs/batch-skip.md).
 *
 * One Rule object per qualifying rule. An activation is one edge tuple with
 * one payload set (the payload columns of the payload atom for the edge's
 * route). Each set gets an id from an exact intern table: sets are kept in a
 * canonical (sorted) order, hashed with 128 bits, and on a hash match the
 * stored rows are compared, so equal ids mean equal sets. The target table
 * holds the (key, set id) pairs of activations that ran. An activation whose
 * pair is already there is skipped.
 *
 * Run-time switches (environment), see Rule::endQuery for the policy:
 *   SOUFFLE_BATCH_SKIP=off               never skip
 *   SOUFFLE_BATCH_SKIP_EXACT=0           ids from the 128-bit hash only (no stored rows, no compare)
 *   SOUFFLE_BATCH_SKIP_MIN_HIT=f         recent share of skipped matches below which a rule stops (0.5)
 *   SOUFFLE_BATCH_SKIP_DECAY=f           per-query decay of the recent share (0.9)
 *   SOUFFLE_BATCH_SKIP_PROBE=n           skipping queries before a rule may stop (8)
 *   SOUFFLE_BATCH_SKIP_REPROBE=n         plain queries before a stopped rule tries again (32, doubling)
 *   SOUFFLE_BATCH_SKIP_MIN_ACTS=n        activations before any verdict (20000)
 *   SOUFFLE_BATCH_SKIP_MIN_QUERIES=n     or queries, with at least MIN_ACTS/10 activations (32)
 *   SOUFFLE_BATCH_SKIP_EXIT_HIT=f        never-fires share: below it a rule stops at once, in queries too (0.1)
 *   SOUFFLE_BATCH_SKIP_EXIT=final        never-fires stop is for good and frees the tables (old policy);
 *                                        default "backoff": the stop is a back-off like any other, judged
 *                                        per probe window, and the rule re-probes later
 *   SOUFFLE_BATCH_SKIP_FIRST_MAX_ROWS=n  before MIN_ACTS, payload-delta queries larger than this run plain (100000)
 *   SOUFFLE_BATCH_SKIP_STATS=1           print per-rule counters to stderr at the end of the loop
 *
 ***********************************************************************/

#pragma once

#include "souffle/RamTypes.h"
#include "souffle/utility/ParallelUtil.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_set>
#include <string>
#include <unordered_map>
#include <vector>

namespace souffle::batchskip {

inline uint64_t mix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

/** Profiling build (-DSOUFFLE_BATCH_SKIP_PROFILE): per-phase timers in the generated code. */
#ifdef SOUFFLE_BATCH_SKIP_PROFILE
#define BS_PROF(...) __VA_ARGS__
#else
#define BS_PROF(...)
#endif

inline uint64_t nowNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
}

inline uint64_t word(RamDomain v) {
    return static_cast<uint64_t>(static_cast<RamUnsigned>(v));
}

/** SetRef::b of an id that is a set-layout relation's frozen set id (intern ids have b == 0). */
constexpr uint64_t SET_LAYOUT_TAG = 0x5e71a4071a40e7ULL;

struct SetRef {
    uint64_t a = 0;
    uint64_t b = 0;
    bool operator==(const SetRef& o) const {
        return a == o.a && b == o.b;
    }
};

/** Counters kept per thread and merged after each parallel loop. */
struct LocalStats {
    uint64_t acts = 0;
    uint64_t hits = 0;
    uint64_t skippedElems = 0;
    uint64_t performedElems = 0;
    uint64_t cacheHits = 0;
    uint64_t layoutIds = 0;  // payload sets identified by a set-layout frozen set id
    uint64_t pendActs = 0;  // not yet published to the rule's in-query counters
    uint64_t pendHits = 0;
    uint64_t pendElems = 0;
    uint64_t pendSkipped = 0;
    // profiling build only
    uint64_t busyNs = 0;
    uint64_t claimNs = 0;
    uint64_t claimWaitNs = 0;
    uint64_t internNs = 0;
};

/** Per-rule phase times (profiling build). */
struct Prof {
    uint64_t skipQueries = 0, plainQueries = 0;
    uint64_t skipQueryNs = 0, plainQueryNs = 0;
    uint64_t prepNs = 0;
    // per shape: [0] edge outer (E delta), [1] payload outer (P delta)
    uint64_t regions[2] = {0, 0}, regionNs[2] = {0, 0}, imbalanceNs[2] = {0, 0}, busyNs[2] = {0, 0};
    uint64_t curMax = 0, curSum = 0, curCnt = 0;
    uint64_t claimNs = 0, claimWaitNs = 0, internNs = 0;
};

/** Per-thread scratch: canonical rows of the current set, a route cache, and counters. */
template <std::size_t W, std::size_t R>
struct Local {
    struct RouteHash {
        std::size_t operator()(const std::array<RamDomain, R>& r) const {
            uint64_t h = 0x51ed270b27b5d7a1ULL;
            for (std::size_t i = 0; i < R; i++) {
                h = mix64(h ^ word(r[i]));
            }
            return static_cast<std::size_t>(h);
        }
    };
    struct Cached {
        SetRef ref;
        std::size_t n;
    };
    std::vector<std::array<RamDomain, W>> rows;
    std::unordered_map<std::array<RamDomain, R>, Cached, RouteHash> cache;
    LocalStats st;
};

/** Small spin lock for short critical sections. */
struct SpinLock {
    std::atomic<bool> f{false};
    void lock() {
        for (;;) {
            if (!f.exchange(true, std::memory_order_acquire)) {
                return;
            }
            while (f.load(std::memory_order_relaxed)) {
#if defined(__x86_64__) || defined(__i386__)
                __builtin_ia32_pause();
#endif
            }
        }
    }
    void unlock() {
        f.store(false, std::memory_order_release);
    }
};

inline int threadIndex() {
#ifdef _OPENMP
    return omp_get_thread_num();
#else
    return 0;
#endif
}

inline int maxThreads() {
#ifdef _OPENMP
    return omp_get_max_threads();
#else
    return 1;
#endif
}

/** Hash of the given columns of a row (route of a payload tuple). */
template <std::size_t N, class Row>
inline uint64_t hashAt(const Row& r, const std::array<std::size_t, N>& cols) {
    uint64_t h = 0x8f1bbcdc6ed9eba1ULL;
    for (std::size_t i = 0; i < N; i++) {
        h = mix64(h ^ word(r[cols[i]]));
    }
    return h;
}

/** Number of route buckets used to group a payload delta in parallel. */
inline std::size_t bucketsFor(std::size_t n, std::size_t threads) {
    if (threads <= 1 || n < 2) {
        return 1;
    }
    return n < 4096 ? threads : threads * 8;
}

/** A route group of the sorted payload delta: rows [b, e), n edges. */
struct GroupTask {
    std::size_t b, e, n;
};

/** Work item: edges with ordinals [lo, hi) of the route group with rows [b, e). */
struct SliceTask {
    std::size_t b, e, lo, hi;
};

/**
 * Split route groups into work items of about equal weight (rows x edges), so that one heavy group
 * does not hold up a parallel loop. A group's slices partition its edges.
 */
inline void planSlices(const std::vector<std::vector<GroupTask>>& groups, std::vector<SliceTask>& tasks,
        std::size_t threads) {
    tasks.clear();
    uint64_t total = 0;
    for (const auto& v : groups) {
        for (const auto& g : v) {
            total += static_cast<uint64_t>(g.e - g.b) * g.n;
        }
    }
    const uint64_t target = total / (threads * 16 + 1) + 1;
    for (const auto& v : groups) {
        for (const auto& g : v) {
            const uint64_t w = static_cast<uint64_t>(g.e - g.b) * g.n;
            const auto k = static_cast<std::size_t>(std::min<uint64_t>(w / target + 1, g.n));
            for (std::size_t j = 0; j < k; j++) {
                tasks.push_back(SliceTask{g.b, g.e, j * g.n / k, (j + 1) * g.n / k});
            }
        }
    }
}

template <std::size_t K, std::size_t W>
class Rule {
public:
    Rule() = default;
    Rule(const Rule&) = delete;
    Rule& operator=(const Rule&) = delete;

    /** Called before the loop that evaluates the rule. */
    void begin(const char* ruleName) {
        clear();
        name = ruleName;
        const char* off = std::getenv("SOUFFLE_BATCH_SKIP");
        on.store(!(off != nullptr && (std::strcmp(off, "off") == 0 || std::strcmp(off, "0") == 0)));
        const char* ex = std::getenv("SOUFFLE_BATCH_SKIP_EXACT");
        exact = !(ex != nullptr && std::strcmp(ex, "0") == 0);
        const char* ma = std::getenv("SOUFFLE_BATCH_SKIP_MIN_ACTS");
        minActs = ma != nullptr ? std::strtoull(ma, nullptr, 10) : 20000;
        const char* mq = std::getenv("SOUFFLE_BATCH_SKIP_MIN_QUERIES");
        minQueries = mq != nullptr ? std::strtoull(mq, nullptr, 10) : 32;
        auto envD = [](const char* n, double d) {
            const char* e = std::getenv(n);
            return e != nullptr ? std::strtod(e, nullptr) : d;
        };
        exitHit = envD("SOUFFLE_BATCH_SKIP_EXIT_HIT", 0.10);
        const char* za = std::getenv("SOUFFLE_BATCH_SKIP_ZERO_ACTS");
        zeroActs = za != nullptr ? std::strtoull(za, nullptr, 10) : 1000;
        const char* iq = std::getenv("SOUFFLE_BATCH_SKIP_IN_QUERY");
        inQuery = iq != nullptr && std::strcmp(iq, "0") != 0;
        const char* ec = std::getenv("SOUFFLE_BATCH_SKIP_EXIT_CONFIRM");
        exitConfirm = std::max<uint64_t>(1, ec != nullptr ? std::strtoull(ec, nullptr, 10) : 2);
        const char* xm = std::getenv("SOUFFLE_BATCH_SKIP_EXIT");
        exitFinal = xm != nullptr && std::strcmp(xm, "final") == 0;
        decay = envD("SOUFFLE_BATCH_SKIP_DECAY", 0.9);
        probeLen = static_cast<uint64_t>(envD("SOUFFLE_BATCH_SKIP_PROBE", 8));
        reprobe = static_cast<uint64_t>(envD("SOUFFLE_BATCH_SKIP_REPROBE", 32));
        reprobeWait = reprobe;
        probeMaxRows = static_cast<uint64_t>(envD("SOUFFLE_BATCH_SKIP_FIRST_MAX_ROWS", 100000));
        const char* mh = std::getenv("SOUFFLE_BATCH_SKIP_MIN_HIT");
        minHit = mh != nullptr ? std::strtod(mh, nullptr) : 0.50;
        const char* ps = std::getenv("SOUFFLE_BATCH_SKIP_STATS");
        printStats = ps != nullptr && std::strcmp(ps, "0") != 0;
        const char* tr = std::getenv("SOUFFLE_BATCH_SKIP_TRACE");
        trace = tr != nullptr && std::strcmp(tr, "0") != 0;
        BS_PROF(noSkip = std::getenv("SOUFFLE_BATCH_SKIP_PROF_NOSKIP") != nullptr;)
        if (!on.load()) {
            decided.store(2);  // switched off at run time: never probe
            freed = true;
        } else if (!table) {
            // the running-query claim table (64 KB): only while the loop of the rule runs
            table = std::make_unique<TShard[]>(TSHARDS);
        }
    }

    bool active() const {
        return on.load(std::memory_order_relaxed);
    }

    /**
     * Whether this query runs the skipping form. Before the rule has minActs activations, a
     * payload-delta query (which groups its whole delta before the first claim) with more than
     * probeMaxRows outer tuples runs plain: a rule that never skips would otherwise pay the grouping of
     * a huge delta before the in-query check can stop it. Edge-delta queries keep the plain loop order
     * and stop claiming as soon as the in-query check fires, so they always may skip.
     */
    bool useSkip(bool payloadOuter, std::size_t outerSize) const {
        if (!active()) {
            return false;
        }
        return !payloadOuter || st.acts >= minActs || outerSize <= probeMaxRows;
    }

    /** Id of the set in rows (rows are reordered into canonical order). */
    SetRef intern(std::vector<std::array<RamDomain, W>>& rows) {
        if (!std::is_sorted(rows.begin(), rows.end())) {
            std::sort(rows.begin(), rows.end());
        }
        uint64_t a = 0x243f6a8885a308d3ULL ^ rows.size();
        uint64_t b = 0x13198a2e03707344ULL + rows.size() * 0x9e3779b97f4a7c15ULL;
        for (const auto& r : rows) {
            for (std::size_t i = 0; i < W; i++) {
                const uint64_t v = word(r[i]);
                a = mix64(a ^ v);
                b = mix64(b + (v ^ 0xa4093822299f31d0ULL));
            }
        }
        if (!exact) {
            return SetRef{a, b};
        }
        Shard& sh = sets[a >> (64 - SHARD_BITS)];
        std::lock_guard<std::mutex> lock(sh.m);
        sh.lookups++;
        auto range = sh.byHash.equal_range(a);
        for (auto it = range.first; it != range.second; ++it) {
            const Rec& rec = sh.recs[it->second];
            if (rec.b == b && rec.n == rows.size()) {
                if (std::equal(rows.begin(), rows.end(), sh.rows.begin() + static_cast<std::ptrdiff_t>(rec.off))) {
                    sh.found++;
                    return SetRef{(static_cast<uint64_t>(&sh - sets) << 40) | it->second, 0};
                }
                sh.collisions++;
            }
        }
        const uint64_t idx = sh.recs.size();
        sh.recs.push_back(Rec{b, sh.rows.size(), rows.size()});
        sh.rows.insert(sh.rows.end(), rows.begin(), rows.end());
        sh.byHash.emplace(a, idx);
        return SetRef{(static_cast<uint64_t>(&sh - sets) << 40) | idx, 0};
    }

    /**
     * Record an activation: true when it must run (first time for this key and set, or the rule has been
     * switched off), false to skip.
     */
    template <std::size_t R>
    bool claim(Local<W, R>& loc, const std::array<RamDomain, K>& key, const SetRef& s, std::size_t n) {
        if (!active()) {
            return true;
        }
        loc.st.acts++;
        Key k{key, s};
        const uint64_t h = KeyHash{}(k) | 1;
        bool inserted;
        if (frozen.contains(k, h)) {
            inserted = false;
        } else {
            const std::size_t t = static_cast<std::size_t>(h >> (64 - TSHARD_BITS));
            TShard& sh = table[t];
            BS_PROF(const uint64_t t0 = nowNs();)
            sh.lk.lock();
            BS_PROF(loc.st.claimWaitNs += nowNs() - t0;)
            inserted = sh.insert(k, h);
            if (inserted && sh.n == 1) {
                // first claim of this shard in the query: endQuery visits only listed shards
                touched[touchedCount.fetch_add(1, std::memory_order_relaxed)] = static_cast<uint16_t>(t);
            }
            sh.lk.unlock();
        }
        loc.st.pendElems += n;
        BS_PROF(if (noSkip) { inserted = true; })
        if (inserted) {
            loc.st.performedElems += n;
        } else {
            loc.st.hits++;
            loc.st.pendHits++;
            loc.st.skippedElems += n;
            loc.st.pendSkipped += n;
        }
        if (++loc.st.pendActs == 4096) {
            publish(loc.st);
        }
        return inserted;
    }

    /**
     * Publish a thread's recent counts (current probe window). With SOUFFLE_BATCH_SKIP_IN_QUERY=1 (the
     * old policy) this also switches the rule off inside a query when it rarely hits so far. That
     * verdict depends on which activations the threads happened to run first: early in a query few
     * sets are claimed yet, so the share of skips seen so far is lower than the final share of the
     * query, and the same program could stop a rule in one run and keep it in the next. By default
     * all verdicts are taken in endQuery, on counts of whole queries, which do not depend on the
     * thread schedule.
     */
    void publish(LocalStats& ls) {
        const uint64_t a = gActs.fetch_add(ls.pendActs, std::memory_order_relaxed) + ls.pendActs;
        const uint64_t e = gElems.fetch_add(ls.pendElems, std::memory_order_relaxed) + ls.pendElems;
        const uint64_t k = gSkipped.fetch_add(ls.pendSkipped, std::memory_order_relaxed) + ls.pendSkipped;
        ls.pendActs = ls.pendHits = ls.pendElems = ls.pendSkipped = 0;
        if (!inQuery) {
            return;
        }
        if ((a >= minActs && static_cast<double>(k) < exitHit * static_cast<double>(e)) ||
                (zeroActs != 0 && a >= zeroActs && k == 0)) {
            if (trace) {
                inqCause.store((a >= minActs && static_cast<double>(k) < exitHit * static_cast<double>(e)) ? 1 : 2);
                inqActs.store(a);
            }
            if (exitFinal) {
                decided.store(2);  // never-fires exit: off for good
            } else {
                exitPending.store(true, std::memory_order_relaxed);  // endQuery books the back-off
            }
            on.store(false, std::memory_order_relaxed);
        }
    }

    template <std::size_t R>
    void merge(Local<W, R>& loc) {
        if (loc.st.pendActs > 0 && active()) {
            publish(loc.st);
        }
        std::lock_guard<std::mutex> lock(statsLock);
        st.acts += loc.st.acts;
        st.hits += loc.st.hits;
        st.skippedElems += loc.st.skippedElems;
        st.performedElems += loc.st.performedElems;
        st.cacheHits += loc.st.cacheHits;
        st.layoutIds += loc.st.layoutIds;
        prof.curSum += loc.st.busyNs;
        prof.curMax = std::max(prof.curMax, loc.st.busyNs);
        prof.curCnt++;
        prof.claimNs += loc.st.claimNs;
        prof.claimWaitNs += loc.st.claimWaitNs;
        prof.internNs += loc.st.internNs;
    }

    Prof prof;

    void profRegion(uint64_t ns, int shape) {
        prof.regions[shape]++;
        prof.regionNs[shape] += ns;
        if (prof.curCnt > 0) {
            prof.imbalanceNs[shape] += prof.curMax - prof.curSum / prof.curCnt;
            prof.busyNs[shape] += prof.curSum / prof.curCnt;
        }
        prof.curMax = prof.curSum = prof.curCnt = 0;
    }

    void profQuery(bool skipping, uint64_t ns) {
        if (skipping) {
            prof.skipQueries++;
            prof.skipQueryNs += ns;
        } else {
            prof.plainQueries++;
            prof.plainQueryNs += ns;
        }
    }

    /**
     * Once per query of the rule (serial), whether it skipped or ran plain. Policy:
     *  - never-fires stop: when the rule skips under exitHit of its matches in the current probe window
     *    (since it last switched on) after minActs activations, it stops at once; also checked inside
     *    queries. By default this is a back-off like the one below (tables kept, re-probe later), so a
     *    rule whose hits come late in the run is not lost; SOUFFLE_BATCH_SKIP_EXIT=final makes it
     *    for good and frees the tables (the old policy);
     *  - while skipping: after probeQueries skipping queries, turn off when the recent share of skipped
     *    matches (decayed by `decay` per query, so large queries weigh most) is under minHit;
     *  - while off: re-probe (skip again) after reprobeQueries queries; each stop doubles the wait (up to
     *    1024). Tables are kept while off, so a probe still finds the claims of earlier skipping periods.
     */
    void endQuery() {
        endQueryImpl();
        if (trace) {
            std::fprintf(stderr, "bs-trace %s q=%llu act=%llu elems=%llu skipped=%llu was=%d now=%d why=%d inq_acts=%llu\n",
                    name.c_str(), (unsigned long long)queries, (unsigned long long)tQa, (unsigned long long)tQe,
                    (unsigned long long)tQs, tWas ? 1 : 0, active() ? 1 : 0, tWhy, (unsigned long long)inqActs.load());
            inqActs.store(0);
        }
    }

    void endQueryImpl() {
        queries++;
        const uint64_t qe = st.skippedElems + st.performedElems - lastElems;
        const uint64_t qs = st.skippedElems - lastSkipped;
        tQe = qe;
        tQs = qs;
        lastElems = st.skippedElems + st.performedElems;
        lastSkipped = st.skippedElems;
        const bool wasSkipping = active() || exitPending.load();
        const uint64_t qa = st.acts - lastActsT;
        lastActsT = st.acts;
        int why = 0;  // trace: 1/2 in-query (minActs/zero), 3 enough+exitHit, 4 zero at end, 5 minHit off, 6 reprobe
        if (trace && exitPending.load()) {
            why = inqCause.load();
        }
        bool stop = false;  // never-fires stop, back-off mode
        tQa = qa;
        tWas = wasSkipping;
        struct WhySet {
            int& w;
            int& o;
            ~WhySet() { o = w; }
        } whySet{why, tWhy};
        if (decided.load() != 2 && (wasSkipping || exitFinal)) {
            // the old policy (exitFinal) judges the whole run so far; the back-off judges the window
            const uint64_t wActs = st.acts - winActs0;
            const double elems = static_cast<double>(st.skippedElems + st.performedElems - winElems0);
            const double skipped = static_cast<double>(st.skippedElems - winSkipped0);
            // never-fires: enough activations. The old policy also judged after minQueries queries with a
            // tenth of that; the back-off does not: such queries are cheap, so stopping them saves little
            // and a rule whose hits come late loses the queries it sits out.
            const bool enough =
                    wActs >= minActs || (exitFinal && queries >= minQueries && wActs >= minActs / 10);
            // zero-hit stop: zeroActs activations of the window without one skipped match. If the
            // rule skipped exitHit (10%) of its matches, a window of 1000 activations without a
            // single skip would be very unlikely, so the never-fires verdict needs no more evidence.
            const bool zeroHit = zeroActs != 0 && wActs >= zeroActs && st.skippedElems == winSkipped0;
            // hysteresis: the never-fires verdict (enough activations under exitHit, or no hit at all) must
            // hold at exitConfirm consecutive query ends that saw activations, so no query is judged alone
            bool neverFires = false;
            if ((enough && skipped < exitHit * elems) || zeroHit) {
                if (qa != 0 && ++exitStrikes >= exitConfirm) {
                    neverFires = true;
                }
            } else {
                exitStrikes = 0;
            }
            if (neverFires && why == 0) {
                why = (enough && skipped < exitHit * elems) ? 3 : 4;
            }
            if (exitPending.exchange(false) || neverFires) {
                exitStrikes = 0;
                if (exitFinal) {
                    decided.store(2);
                } else {
                    stop = true;
                    exits++;
                }
            }
        }
        if (decided.load() == 2) {
            if (!freed) {
                on.store(false);
                report("off for good (rarely skips)");
                freeTables();
                freed = true;
            }
            return;
        }
        if (active() || stop) {
            skipQueries++;
            probeQueries++;
            recentElems = recentElems * decay + static_cast<double>(qe);
            recentSkipped = recentSkipped * decay + static_cast<double>(qs);
            // move this query's claims into the read-only table that the next queries probe without locks
            const std::size_t nTouched = touchedCount.exchange(0, std::memory_order_relaxed);
            for (std::size_t j = 0; table && j < nTouched; j++) {
                TShard& sh = table[touched[j]];
                for (std::size_t i = 0; i < sh.hs.size(); i++) {
                    if (sh.hs[i] != 0) {
                        frozen.insert(sh.keys[i], sh.hs[i]);
                    }
                }
                sh.reset();
            }
            if (stop) {
                on.store(false);
                switchOff();
            } else if (st.acts >= minActs && probeQueries >= probeLen) {
                if (recentSkipped < minHit * recentElems) {
                    why = 5;
                    on.store(false);
                    switchOff();
                } else {
                    reprobeWait = reprobe;
                }
            }
        } else {
            plainQueries++;
            if (++offQueries >= reprobeWait) {
                probeQueries = 0;
                recentElems = recentSkipped = 0;
                reprobes++;
                why = 6;
                exitStrikes = 0;
                if (!exitFinal) {
                    // new probe window for the never-fires check
                    winActs0 = st.acts;
                    winElems0 = st.skippedElems + st.performedElems;
                    winSkipped0 = st.skippedElems;
                    gActs.store(0);
                    gElems.store(0);
                    gSkipped.store(0);
                }
                on.store(true);
            }
        }
    }

    /** Book a switch-off (the caller has cleared `on`): a failed probe waits twice as long before the next. */
    void switchOff() {
        offQueries = 0;
        switchesOff++;
        reprobeWait = switchesOff == 1 ? reprobe : std::min<uint64_t>(reprobeWait * 2, 1024);
    }

    /** After the loop. */
    void finish() {
        report("end");
        clear();
        table.reset();
    }

private:
    static constexpr std::size_t SHARD_BITS = 6;
    static constexpr std::size_t SHARDS = std::size_t(1) << SHARD_BITS;
    static constexpr std::size_t TSHARD_BITS = 10;
    static constexpr std::size_t TSHARDS = std::size_t(1) << TSHARD_BITS;

    struct Rec {
        uint64_t b;
        std::size_t off;
        std::size_t n;
    };
    struct Shard {
        std::mutex m;
        std::unordered_multimap<uint64_t, uint64_t> byHash;
        std::vector<Rec> recs;
        std::vector<std::array<RamDomain, W>> rows;
        uint64_t lookups = 0;
        uint64_t found = 0;
        uint64_t collisions = 0;
    };
    struct Key {
        std::array<RamDomain, K> k;
        SetRef s;
        bool operator==(const Key& o) const {
            return k == o.k && s == o.s;
        }
    };
    struct KeyHash {
        std::size_t operator()(const Key& x) const {
            uint64_t h = mix64(x.s.a ^ mix64(x.s.b));
            for (std::size_t i = 0; i < K; i++) {
                h = mix64(h ^ word(x.k[i]));
            }
            return static_cast<std::size_t>(h);
        }
    };
    /** One shard of the target table: open addressing, slot hash 0 = empty. */
    struct alignas(64) TShard {
        SpinLock lk;
        std::vector<uint64_t> hs;
        std::vector<Key> keys;
        std::size_t n = 0;
        bool insert(const Key& k, uint64_t h) {
            if (2 * (n + 1) > hs.size()) {
                grow();
            }
            const std::size_t mask = hs.size() - 1;
            std::size_t i = static_cast<std::size_t>(h) & mask;
            while (hs[i] != 0) {
                if (hs[i] == h && keys[i] == k) {
                    return false;
                }
                i = (i + 1) & mask;
            }
            hs[i] = h;
            keys[i] = k;
            n++;
            return true;
        }
        void grow() {
            std::vector<uint64_t> oh;
            std::vector<Key> ok;
            oh.swap(hs);
            ok.swap(keys);
            const std::size_t cap = oh.empty() ? 16 : 2 * oh.size();
            hs.assign(cap, 0);
            keys.resize(cap);
            for (std::size_t j = 0; j < oh.size(); j++) {
                if (oh[j] != 0) {
                    std::size_t i = static_cast<std::size_t>(oh[j]) & (cap - 1);
                    while (hs[i] != 0) {
                        i = (i + 1) & (cap - 1);
                    }
                    hs[i] = oh[j];
                    keys[i] = ok[j];
                }
            }
        }
        void reset() {
            std::vector<uint64_t>().swap(hs);
            std::vector<Key>().swap(keys);
            n = 0;
        }
    };

    /** Claims of finished queries: open addressing, read without locks during a query. */
    struct Frozen {
        std::vector<uint64_t> hs;
        std::vector<Key> keys;
        std::size_t n = 0;
        bool contains(const Key& k, uint64_t h) const {
            if (hs.empty()) {
                return false;
            }
            const std::size_t mask = hs.size() - 1;
            std::size_t i = static_cast<std::size_t>(h) & mask;
            while (hs[i] != 0) {
                if (hs[i] == h && keys[i] == k) {
                    return true;
                }
                i = (i + 1) & mask;
            }
            return false;
        }
        void insert(const Key& k, uint64_t h) {
            if (2 * (n + 1) > hs.size()) {
                grow();
            }
            const std::size_t mask = hs.size() - 1;
            std::size_t i = static_cast<std::size_t>(h) & mask;
            while (hs[i] != 0) {
                i = (i + 1) & mask;
            }
            hs[i] = h;
            keys[i] = k;
            n++;
        }
        void grow() {
            std::vector<uint64_t> oh;
            std::vector<Key> ok;
            oh.swap(hs);
            ok.swap(keys);
            const std::size_t cap = oh.empty() ? 1024 : 2 * oh.size();
            hs.assign(cap, 0);
            keys.resize(cap);
            n = 0;
            for (std::size_t j = 0; j < oh.size(); j++) {
                if (oh[j] != 0) {
                    insert(ok[j], oh[j]);
                }
            }
        }
        void reset() {
            std::vector<uint64_t>().swap(hs);
            std::vector<Key>().swap(keys);
            n = 0;
        }
    };
    Frozen frozen;

    void freeTables() {
        for (auto& sh : sets) {
            std::unordered_multimap<uint64_t, uint64_t>().swap(sh.byHash);
            std::vector<Rec>().swap(sh.recs);
            std::vector<std::array<RamDomain, W>>().swap(sh.rows);
        }
        for (std::size_t t = 0; table && t < TSHARDS; t++) {
            table[t].reset();
        }
        touchedCount.store(0, std::memory_order_relaxed);
        frozen.reset();
    }

    void clear() {
        freeTables();
        for (auto& sh : sets) {
            sh.lookups = sh.found = sh.collisions = 0;
        }
        st = LocalStats{};
        prof = Prof{};
        queries = 0;
        disabledAt = 0;
        decided.store(0);
        lastElems = lastSkipped = skipQueries = plainQueries = probeQueries = offQueries = 0;
        lastActsT = 0;
        exitStrikes = 0;
        switchesOff = reprobes = 0;
        reprobeWait = reprobe;
        exitPending.store(false);
        winActs0 = winElems0 = winSkipped0 = exits = 0;
        recentElems = recentSkipped = 0;
        gActs.store(0);
        gHits.store(0);
        gElems.store(0);
        gSkipped.store(0);
        freed = false;
    }

    void report(const char* when) {
        if (!printStats) {
            return;
        }
        uint64_t lookups = 0, found = 0, collisions = 0, nsets = 0, nrows = 0, nkeys = 0;
        for (auto& sh : sets) {
            lookups += sh.lookups;
            found += sh.found;
            collisions += sh.collisions;
            nsets += sh.recs.size();
            nrows += sh.rows.size();
        }
        nkeys = frozen.n;
        for (std::size_t t = 0; table && t < TSHARDS; t++) {
            nkeys += table[t].n;
        }
        const uint64_t elems = st.skippedElems + st.performedElems;
        std::fprintf(stderr,
                "batch-skip [%s] %s\n  acts=%llu hits=%llu (%.1f%%) elems=%llu skipped=%llu (%.1f%%) "
                "cache_hits=%llu layout_ids=%llu queries=%llu exact=%d\n  sets: lookups=%llu found=%llu collisions=%llu "
                "stored=%llu rows=%llu (%.1f MB) keys=%llu\n",
                when, name.c_str(), (unsigned long long)st.acts, (unsigned long long)st.hits,
                st.acts ? 100.0 * st.hits / st.acts : 0.0, (unsigned long long)elems,
                (unsigned long long)st.skippedElems, elems ? 100.0 * st.skippedElems / elems : 0.0,
                (unsigned long long)st.cacheHits, (unsigned long long)st.layoutIds, (unsigned long long)queries, exact ? 1 : 0,
                (unsigned long long)lookups, (unsigned long long)found, (unsigned long long)collisions,
                (unsigned long long)nsets, (unsigned long long)nrows,
                nrows * sizeof(std::array<RamDomain, W>) / 1e6, (unsigned long long)nkeys);
        std::fprintf(stderr,
                "  policy: skipping_queries=%llu plain_queries=%llu switched_off=%llu reprobes=%llu "
                "never_fires_stops=%llu\n",
                (unsigned long long)skipQueries, (unsigned long long)plainQueries, (unsigned long long)switchesOff,
                (unsigned long long)reprobes, (unsigned long long)exits);
#ifdef SOUFFLE_BATCH_SKIP_PROFILE
        const auto& p = prof;
        std::fprintf(stderr,
                "  prof: skip_queries=%llu %.3fs plain_queries=%llu %.3fs prep=%.3fs claim=%.3fs claim_wait=%.3fs "
                "intern=%.3fs (thread sums)\n  prof E-outer: regions=%llu region=%.3fs busy_mean=%.3fs imbalance=%.3fs\n"
                "  prof P-outer: regions=%llu region=%.3fs busy_mean=%.3fs imbalance=%.3fs\n",
                (unsigned long long)p.skipQueries, p.skipQueryNs / 1e9, (unsigned long long)p.plainQueries,
                p.plainQueryNs / 1e9, p.prepNs / 1e9, p.claimNs / 1e9, p.claimWaitNs / 1e9, p.internNs / 1e9,
                (unsigned long long)p.regions[0], p.regionNs[0] / 1e9, p.busyNs[0] / 1e9, p.imbalanceNs[0] / 1e9,
                (unsigned long long)p.regions[1], p.regionNs[1] / 1e9, p.busyNs[1] / 1e9, p.imbalanceNs[1] / 1e9);
#endif
    }

    Shard sets[SHARDS];
    std::unique_ptr<TShard[]> table;  // TSHARDS shards, allocated by begin() when the rule may skip
    // shards of `table` with claims of the running query, each listed once (when its count turns 1)
    std::array<uint16_t, TSHARDS> touched{};
    std::atomic<std::size_t> touchedCount{0};
    std::mutex statsLock;
    LocalStats st;
    std::string name;
    std::atomic<bool> on{true};
    bool exact = true;
    std::atomic<int> decided{0};  // 0 undecided, 1 keep skipping, 2 off
    std::atomic<uint64_t> gActs{0};
    std::atomic<uint64_t> gHits{0};
    std::atomic<uint64_t> gElems{0};
    std::atomic<uint64_t> gSkipped{0};
    bool freed = false;
    bool noSkip = false;  // profiling build: do all table work but never skip
    bool printStats = false;
    uint64_t minActs = 20000;
    uint64_t zeroActs = 1000;
    uint64_t minQueries = 32;
    double exitHit = 0.10;
    bool exitFinal = false;              // SOUFFLE_BATCH_SKIP_EXIT=final: never-fires stop is for good
    std::atomic<bool> exitPending{false};
    bool trace = false;  // SOUFFLE_BATCH_SKIP_TRACE: one line per query on stderr
    bool inQuery = false;      // SOUFFLE_BATCH_SKIP_IN_QUERY=1: the old in-query never-fires stop
    uint64_t exitConfirm = 2;  // SOUFFLE_BATCH_SKIP_EXIT_CONFIRM: query ends the never-fires verdict must hold
    uint64_t exitStrikes = 0;  // consecutive query ends at which it held
    std::atomic<int> inqCause{0};
    std::atomic<uint64_t> inqActs{0};
    uint64_t lastActsT = 0, tQa = 0, tQe = 0, tQs = 0;
    bool tWas = false;
    int tWhy = 0;  // set inside a query by the never-fires check (back-off mode)
    // current probe window (since the rule last switched on): counters at its start
    uint64_t winActs0 = 0, winElems0 = 0, winSkipped0 = 0;
    uint64_t exits = 0;  // never-fires stops (back-off mode)
    double decay = 0.9;
    uint64_t probeLen = 8;
    uint64_t reprobe = 32;
    uint64_t lastElems = 0, lastSkipped = 0, skipQueries = 0, plainQueries = 0, probeQueries = 0, offQueries = 0;
    uint64_t switchesOff = 0, reprobes = 0, reprobeWait = 32;
    uint64_t probeMaxRows = 100000;
    double recentElems = 0, recentSkipped = 0;
    double minHit = 0.50;
    uint64_t queries = 0;
    uint64_t disabledAt = 0;
};

}  // namespace souffle::batchskip
