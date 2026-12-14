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
 *                        1 = finger search at the push: the search starts at the B-tree
 *                            node of the thread's previous head check of R and climbs only as far
 *                            as needed instead of starting at the root;
 *                        2 = deferred, sorted: each thread collects its candidates; every
 *                            SOUFFLE_HCK_BLOCK candidates (and before the flush) it sorts them in
 *                            R's master index order, drops repeats and checks them with finger
 *                            searches;
 *                        3 = adaptive per site: finger search at the push while the site finds
 *                            duplicates; a site whose candidates are almost never in R defers them
 *                            to the flush, where each thread checks its queue sorted (see SiteLane).
 *                        4 = measured cost per insert buffer and round (default; see
 *                            InsertBuffer::closeRound): every rule of the buffer checks at the push
 *                            (as 1) or defers in sorted blocks (as 2) in a round, whichever way
 *                            measured cheaper in whole-round wall time per candidate.
 *   SOUFFLE_HCK_RF=0|1   modes 1 and 4 (default 1): look the candidate up in the thread's recent-push
 *                        filter (SOUFFLE_DUP_RECENT) before the head check; a hit is dropped without
 *                        a B-tree search. The filter then also remembers candidates found in R.
 *   SOUFFLE_HCK_RF_ADAPT=0|1  with SOUFFLE_HCK_RF (default 1): each site and thread measures the
 *                        filter's hit rate on windows of 4096 candidates; a site whose window hits
 *                        under 1/64 of its candidates skips the filter (no lookup, no store) for the
 *                        next 16 windows, then measures again. On spring 2objH, the rules whose
 *                        repeats were derived in earlier rounds (HeapInterproceduralAssign: half of all
 *                        head checks, 0.1% filter hits) pay the filter's hash and cache miss for nothing.
 *   SOUFFLE_HCK_BATCH=0|1  modes 1 and 4 (default 1): a site whose recent-push filter is off
 *                        (SOUFFLE_HCK_RF_ADAPT: its repeats were derived in earlier rounds, not in
 *                        this one) checks its candidates in batches of 32 (HeadBatch): the B-tree
 *                        descents of a batch are interleaved, so their cache misses overlap. A
 *                        candidate found in R is dropped; for the others the rule's conditions after
 *                        the head check are evaluated from values saved with the candidate. On spring
 *                        2objH, the rule versions that re-derive pairs already linked through another
 *                        join key (one cache miss per probe) make most of these candidates.
 *   SOUFFLE_HCK_BLOCK=N  block size of mode 2 (default 4096).
 *   SOUFFLE_HCK_DEFER_CAP=N  mode 3 queue size per thread before an early check (default 2^20).
 *   SOUFFLE_HCK_COST_BLOCK=N mode 4 block size (default 65536); rounds under four blocks of candidates
 *                        are not measured.
 *   SOUFFLE_HCK_COST_MARGIN=P mode 4 defers only if deferring is at least P% cheaper (default 20).
 *   SOUFFLE_HCK_STATS=1  print counters to stderr at exit (finger-search steps, deferred checks).
 *
 * Measured on Doop points-to programs (16 threads): mode 1 with RF cuts user CPU by 3-6%; modes
 * 2 and 3 are slower than mode 0. Mode 4 (12 Dec 2026; deferred blocks radix sorted, flush-time
 * drains split over all threads), vs mode 1, 16 threads, 3 reps: sg G10K 42.0 -> 19.5 s, tc G10K
 * 5.2 -> 3.1 s, reach orkut -15%; cvc5 +2.4% (one losing trial round), the other suite cases
 * within 2%. Per-candidate timing (rdtsc around single checks) was tried first and misjudged:
 * single checks look several times dearer than they are in the instruction stream, so cvc5
 * deferred and lost 10-14%.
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
#include <utility>

#if defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#else
#include <chrono>
#endif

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

/** SOUFFLE_HCK: 0 = plain contains, 1 = finger search, 2 = deferred sorted blocks, 3 = adaptive,
 * 4 = measured cost (default). */
inline int mode() {
    static const int v = static_cast<int>(detail::envLong("SOUFFLE_HCK", 4));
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

/** SOUFFLE_HCK_RF_ADAPT: per site, skip the recent-push filter while it rarely hits (default 1). */
inline bool recentAdapt() {
    static const bool v = detail::envLong("SOUFFLE_HCK_RF_ADAPT", 1) != 0;
    return v;
}

/** SOUFFLE_HCK_BATCH: sites with the recent-push filter off check in interleaved batches (default 1). */
inline bool batchOn() {
    static const bool v = detail::envLong("SOUFFLE_HCK_BATCH", 1) != 0;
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

/** SOUFFLE_HCK_COST_BLOCK: mode 4 block size (default 65536). */
inline std::size_t costBlock() {
    static const std::size_t v =
            static_cast<std::size_t>(std::max(256L, detail::envLong("SOUFFLE_HCK_COST_BLOCK", 65536)));
    return v;
}

/** SOUFFLE_HCK_COST_MARGIN: mode 4 defers if deferred cost < (100 - P)% of the immediate cost. */
inline double costMargin() {
    static const double v =
            1.0 - static_cast<double>(std::min(90L, std::max(0L, detail::envLong("SOUFFLE_HCK_COST_MARGIN", 20)))) / 100.0;
    return v;
}

/** A cheap clock for mode 4: TSC ticks where available, else nanoseconds. Only ratios are used. */
inline std::uint64_t ticks() {
#if defined(__x86_64__) || defined(__i386__)
    return __rdtsc();
#else
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
#endif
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
    // SOUFFLE_HCK_RF_ADAPT: recent-filter lookups and hits of the current window; candidates left
    // to check without the filter
    std::uint32_t rfN = 0;
    std::uint32_t rfHits = 0;
    std::uint32_t rfOff = 0;

    static constexpr std::uint32_t RfWindow = 4096;
    /** Record one recent-filter lookup; after a window with under 1/64 hits, skip the filter. */
    void recordRecent(bool hit) {
        rfHits += hit ? 1 : 0;
        if (++rfN == RfWindow) {
            if (rfHits * 64 < rfN) {
                rfOff = 16 * RfWindow;
            }
            rfN = rfHits = 0;
        }
    }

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

inline std::atomic<std::uint64_t>& trialCount() {
    static std::atomic<std::uint64_t> n{0};
    return n;
}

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

/**
 * The batch of one head-check site in one thread (SOUFFLE_HCK_BATCH): candidates t with the values
 * x that the rule's conditions after the head check read. Every N candidates, and when the batch
 * goes out of scope (the end of the thread's part of the rule, before the insert buffer is
 * flushed), check(ts, xs, in, n) checks them against R in one interleaved pass and pushes the ones
 * that R does not hold and whose conditions hold.
 */
template <class Tuple, class Extra, class Check>
class HeadBatch {
public:
    static constexpr std::size_t N = 32;
    explicit HeadBatch(Check c) : check(std::move(c)) {}
    ~HeadBatch() {
        flush();
    }
    HeadBatch(const HeadBatch&) = delete;
    HeadBatch& operator=(const HeadBatch&) = delete;

    void add(const Tuple& t, const Extra& x) {
        ts[n] = t;
        xs[n] = x;
        if (++n == N) {
            flush();
        }
    }

    void flush() {
        if (n != 0) {
            const std::size_t m = n;
            n = 0;
            check(ts, xs, in, m);
        }
    }

private:
    Tuple ts[N];
    Extra xs[N];
    bool in[N];
    std::size_t n = 0;
    Check check;
};

template <class Tuple, class Extra, class Check>
HeadBatch<Tuple, Extra, Check> makeHeadBatch(Check c) {
    return HeadBatch<Tuple, Extra, Check>(std::move(c));
}

/** Per-lane counters of deferred checks. */
struct LaneStats {
    std::uint64_t drains = 0;
    std::uint64_t in = 0;
    std::uint64_t uniq = 0;
    std::uint64_t out = 0;
    std::uint64_t sortNs = 0;
    std::uint64_t checkNs = 0;
    std::uint64_t steps[4] = {0, 0, 0, 0};  // finger searches: lookups, climbed, nodes, from root
    std::uint64_t costRounds[2] = {0, 0};    // mode 4: site rounds decided immediate / deferred
    std::uint64_t trials = 0;
};

struct Totals {
    std::atomic<std::uint64_t> drains{0}, in{0}, uniq{0}, out{0}, sortNs{0}, checkNs{0};
    std::atomic<std::uint64_t> steps[4] = {{0}, {0}, {0}, {0}};
    std::atomic<std::uint64_t> costRounds[2] = {{0}, {0}};
    std::atomic<std::uint64_t> trials{0};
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
            "sort-s=%.3f check-s=%.3f finger-lookups=%llu climbed=%llu nodes=%llu from-root=%llu "
            "cost-rounds-imm=%llu cost-rounds-def=%llu trials=%llu\n",
            mode(), block(), (unsigned long long)t.drains.load(), (unsigned long long)t.in.load(),
            (unsigned long long)t.uniq.load(), (unsigned long long)t.out.load(), t.sortNs.load() * 1e-9,
            t.checkNs.load() * 1e-9, (unsigned long long)t.steps[0].load(), (unsigned long long)t.steps[1].load(),
            (unsigned long long)t.steps[2].load(), (unsigned long long)t.steps[3].load(),
            (unsigned long long)t.costRounds[0].load(), (unsigned long long)t.costRounds[1].load(),
            (unsigned long long)(t.trials.load() + trialCount().load()));
}

inline void addStats(const LaneStats& s) {
    if (s.drains == 0 && s.steps[0] == 0 && s.costRounds[0] == 0 && s.costRounds[1] == 0) {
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
    t.costRounds[0] += s.costRounds[0];
    t.costRounds[1] += s.costRounds[1];
    t.trials += s.trials;
}

}  // namespace hck
}  // namespace souffle
