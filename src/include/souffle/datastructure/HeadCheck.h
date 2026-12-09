/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file HeadCheck.h
 *
 * Run-time switches of the head check in compiled programs. A recursive rule pushes a derived
 * tuple t into the insert buffer of the new relation only if the full relation R does not hold
 * it yet (NOT R(t)). R is not written while the round's rules run, so the check can use finger
 * searches and can be deferred to a later point of the round (souffle::bulk::InsertBuffer).
 * The synthesiser routes such checks here (--no-head-check turns that off).
 *
 *   SOUFFLE_HCK=M        0 = R.contains(t) at the push (the original code);
 *                        1 = finger search at the push (default): the search starts at the B-tree
 *                            node of the thread's previous head check of R and climbs only as far
 *                            as needed instead of starting at the root;
 *                        2 = deferred, sorted: each thread collects its candidates; every
 *                            SOUFFLE_HCK_BLOCK candidates (and before the flush) it sorts them in
 *                            R's master index order, drops repeats and checks them with finger
 *                            searches;
 *                        3 = adaptive per site: finger search at the push while the site finds
 *                            duplicates; a site whose candidates are almost never in R defers them
 *                            to the flush, where each thread checks its queue sorted (see SiteLane).
 *   SOUFFLE_HCK_RF=0|1   mode 1 (default 1): look the candidate up in the thread's recent-push
 *                        filter (SOUFFLE_DUP_RECENT) before the head check; a hit is dropped without
 *                        a B-tree search. The filter then also remembers candidates found in R.
 *   SOUFFLE_HCK_BLOCK=N  block size of mode 2 (default 4096).
 *   SOUFFLE_HCK_DEFER_CAP=N  mode 3 queue size per thread before an early check (default 2^20).
 *   SOUFFLE_HCK_STATS=1  print counters to stderr at exit (finger-search steps, deferred checks).
 *
 * Measured on Doop points-to programs (16 threads): mode 1 with RF cuts user CPU by 3-6%; modes
 * 2 and 3 are slower than mode 0. Deferred checks lose the cache locality of the immediate check
 * (a rule usually probes R near the head tuple just before the check), and per-thread blocks are
 * too sparse in R for sorting to make neighbouring candidates share B-tree nodes.
 *
 * None of the modes changes the result.
 *
 ***********************************************************************/

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#ifdef _OPENMP
#include <omp.h>
#endif

namespace souffle {
namespace hck {

namespace detail {
inline long envLong(const char* name, long dflt) {
    const char* e = std::getenv(name);
    if (e == nullptr || *e == '\0') {
        return dflt;
    }
    return std::strtol(e, nullptr, 10);
}
}  // namespace detail

/** SOUFFLE_HCK: 0 = plain contains, 1 = finger search (default), 2 = deferred sorted blocks, 3 = adaptive. */
inline int mode() {
    static const int v = static_cast<int>(detail::envLong("SOUFFLE_HCK", 1));
    return v;
}

/** SOUFFLE_HCK_BLOCK: candidates per thread before a deferred block is checked. */
inline std::size_t block() {
    static const std::size_t v = static_cast<std::size_t>(std::max(16L, detail::envLong("SOUFFLE_HCK_BLOCK", 4096)));
    return v;
}

/** SOUFFLE_HCK_RF: in mode 1, consult the recent-push filter before the head check (default 1). */
inline bool recentFirst() {
    static const bool v = detail::envLong("SOUFFLE_HCK_RF", 1) != 0;
    return v;
}

inline bool statsOn() {
    static const bool v = detail::envLong("SOUFFLE_HCK_STATS", 0) != 0;
    return v;
}

/** SOUFFLE_HCK_DEFER_CAP: mode 3, deferred candidates per thread before they are checked (default 2^20). */
inline std::size_t deferCap() {
    static const std::size_t v =
            static_cast<std::size_t>(std::max(1024L, detail::envLong("SOUFFLE_HCK_DEFER_CAP", 1L << 20)));
    return v;
}

/**
 * Mode 3 state of one head-check site (one rule version's NOT R(t)) for one thread. The site checks
 * at the push (finger search) and counts how many candidates R already holds. After a window of
 * Window checks with under 1/64 duplicates it defers: candidates wait in the thread's queue and are
 * checked at the flush, sorted in R's order (dense, so neighbouring candidates share B-tree nodes).
 * While deferring, every 16th candidate is still checked at the push as a sample; a window whose
 * samples hold more than 1/32 duplicates switches the site back to checking at the push.
 */
struct alignas(64) SiteLane {
    static constexpr std::uint32_t Window = 4096;
    std::uint32_t n = 0;
    std::uint32_t dups = 0;
    std::uint32_t tick = 0;
    bool defer = false;

    void record(bool dup) {
        n++;
        dups += dup ? 1 : 0;
        if (!defer) {
            if (n == Window) {
                defer = dups * 64 < n;
                n = dups = 0;
            }
        } else if (n == Window / 16) {
            defer = dups * 32 <= n;
            n = dups = 0;
        }
    }
};

/** Per-thread SiteLane of one head-check site. */
class Site {
public:
    Site() : n(maxThreadCount()), lanes(new SiteLane[n]) {}
    ~Site() {
        delete[] lanes;
    }
    Site(const Site&) = delete;
    Site& operator=(const Site&) = delete;

    /** The lane of thread i, or nullptr if there are more threads than lanes. */
    SiteLane* lane(std::size_t i) {
        return i < n ? &lanes[i] : nullptr;
    }

private:
    static std::size_t maxThreadCount() {
#ifdef _OPENMP
        return static_cast<std::size_t>(omp_get_max_threads());
#else
        return 1;
#endif
    }
    const std::size_t n;
    SiteLane* lanes;
};

/** Per-lane counters of deferred checks. */
struct LaneStats {
    std::uint64_t drains = 0;
    std::uint64_t in = 0;
    std::uint64_t uniq = 0;
    std::uint64_t out = 0;
    std::uint64_t sortNs = 0;
    std::uint64_t checkNs = 0;
    std::uint64_t steps[4] = {0, 0, 0, 0};  // finger searches: lookups, climbed, nodes, from root
};

struct Totals {
    std::atomic<std::uint64_t> drains{0}, in{0}, uniq{0}, out{0}, sortNs{0}, checkNs{0};
    std::atomic<std::uint64_t> steps[4] = {{0}, {0}, {0}, {0}};
};

inline void printTotals();

inline Totals& totals() {
    static Totals* t = [] {
        auto* p = new Totals();
        std::atexit(printTotals);
        return p;
    }();
    return *t;
}

inline void printTotals() {
    auto& t = totals();
    std::fprintf(stderr,
            "hck-stats: mode=%d block=%zu drains=%llu candidates=%llu unique=%llu survivors=%llu "
            "sort-s=%.3f check-s=%.3f finger-lookups=%llu climbed=%llu nodes=%llu from-root=%llu\n",
            mode(), block(), (unsigned long long)t.drains.load(), (unsigned long long)t.in.load(),
            (unsigned long long)t.uniq.load(), (unsigned long long)t.out.load(), t.sortNs.load() * 1e-9,
            t.checkNs.load() * 1e-9, (unsigned long long)t.steps[0].load(), (unsigned long long)t.steps[1].load(),
            (unsigned long long)t.steps[2].load(), (unsigned long long)t.steps[3].load());
}

inline void addStats(const LaneStats& s) {
    if (s.drains == 0 && s.steps[0] == 0) {
        return;
    }
    auto& t = totals();
    t.drains += s.drains;
    t.in += s.in;
    t.uniq += s.uniq;
    t.out += s.out;
    t.sortNs += s.sortNs;
    t.checkNs += s.checkNs;
    for (int i = 0; i < 4; i++) {
        t.steps[i] += s.steps[i];
    }
}

}  // namespace hck
}  // namespace souffle
