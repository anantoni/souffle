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
 * route). By default (fingerprint mode) a set's id is its order-independent
 * 128-bit fingerprint (per lane the wrapping sum of a strong mix of each row)
 * together with its size; full payload sets of a plain B-tree relation are
 * read from an FpTable (route -> fingerprint, size) that is kept up to date
 * from the deltas, so they are not gathered, sorted or hashed per activation.
 * With SOUFFLE_BATCH_SKIP_FP=0 each set gets an id from an exact intern table:
 * sets are kept in a canonical (sorted) order, hashed with 128 bits, and on a
 * hash match the stored rows are compared, so equal ids mean equal sets. The
 * target table holds the (key, set id) pairs of activations that ran. An
 * activation whose pair is already there is skipped.
 *
 * Run-time switches (environment), see Rule::endQuery for the policy:
 *   SOUFFLE_BATCH_SKIP=off               never skip
 *   SOUFFLE_BATCH_SKIP_FP=0              exact intern table instead of fingerprints (the old behaviour)
 *   SOUFFLE_BATCH_SKIP_FP_AUDIT=1        fingerprint mode, plus exact ids of every set to classify and check
 *                                        every skip (slow; statistics only)
 *   SOUFFLE_BATCH_SKIP_EXACT=0           with FP=0: ids from the 128-bit hash only (no stored rows, no compare)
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
 *   SOUFFLE_BATCH_SKIP_ALONE_MIN_ROWS=n  payload-delta queries smaller than this run plain, in the rule group (512)
 *   SOUFFLE_BATCH_SKIP_STATS=1           print per-rule counters to stderr at the end of the loop
 *   SOUFFLE_BATCH_SKIP_LOCAL=B           per thread, a direct-mapped cache of up to 2^B recent claims of the
 *                                        running query (default 16, 0 = off): a repeated claim is skipped
 *                                        without probing the shared tables
 *
 ***********************************************************************/

#pragma once

#include "souffle/utility/RoundTeam.h"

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
#include <new>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace souffle::batchskip {

/** Allocator that leaves trivially constructible values uninitialised on resize(). */
template <class T>
struct NoInitAlloc : std::allocator<T> {
    template <class U>
    struct rebind {
        using other = NoInitAlloc<U>;
    };
    NoInitAlloc() = default;
    template <class U>
    NoInitAlloc(const NoInitAlloc<U>&) noexcept {}
    template <class U>
    void construct(U* p) noexcept(std::is_nothrow_default_constructible<U>::value) {
        ::new (static_cast<void*>(p)) U;
    }
    template <class U, class... A>
    void construct(U* p, A&&... a) {
        ::new (static_cast<void*>(p)) U(std::forward<A>(a)...);
    }
};

/**
 * The gathered rows of a batch-skip query. The buffer is sized inside an omp single that the whole
 * team waits for, and every row is written by the parallel copy that follows: no zero fill there
 * (it held the team up to ~0.1 s per call on big deltas), and the pages are first touched by the
 * threads that copy into them.
 */
template <class Row>
using RowBuf = std::vector<Row, NoInitAlloc<Row>>;


inline uint64_t mix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

/** Second, independent 64-bit mixer (MurmurHash3 fmix64 with another offset) for the second fingerprint lane. */
inline uint64_t mix64b(uint64_t x) {
    x += 0x632be59bd9b4e019ULL;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    return x ^ (x >> 33);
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

/** Both fingerprint lanes of one row (payload columns in a fixed column order). */
struct RowFp {
    uint64_t a, b;
};

/** Lanes of one row: its payload values in the rule's payload column order. */
template <std::size_t W>
inline RowFp rowFp(const std::array<RamDomain, W>& v) {
    uint64_t a = 0x6a09e667f3bcc909ULL;
    uint64_t b = 0xbb67ae8584caa73bULL;
    for (std::size_t i = 0; i < W; i++) {
        const uint64_t x = word(v[i]);
        a = mix64(a ^ x);
        b = mix64b(b ^ (x * 0x9e3779b97f4a7c15ULL));
    }
    return RowFp{a, b};
}

/**
 * Order-independent fingerprint of a set of rows: per lane the wrapping sum of the rows' lane
 * values, and the number of rows. Rows of a relation are distinct, so a set's fingerprint can be
 * kept incrementally as tuples are added (FpTable).
 */
struct FpAcc {
    uint64_t a = 0, b = 0;
    std::size_t n = 0;
    void add(const RowFp& r) {
        a += r.a;
        b += r.b;
        n++;
    }
};


/**
 * Set id from a fingerprint (fingerprint mode, SOUFFLE_BATCH_SKIP_FP): both lanes, with the size
 * folded into the first. Equal sets always get equal ids; unequal sets get equal ids only on a
 * 128-bit fingerprint collision (docs/batch-skip.md).
 */
inline SetRef fpRef(const FpAcc& f) {
    return SetRef{f.a ^ mix64(static_cast<uint64_t>(f.n) ^ 0x3c6ef372fe94f82bULL), f.b};
}

/** Audit mode: source of a payload set (its route, and 0 for a full set or 1 + query number for a delta group). */
template <std::size_t R>
inline uint64_t srcOf(const std::array<RamDomain, R>& route, uint64_t tag) {
    uint64_t h = mix64(tag ^ 0x7f4a7c159e3779b9ULL);
    for (std::size_t i = 0; i < R; i++) {
        h = mix64(h ^ word(route[i]));
    }
    return h;
}

/** Counters kept per thread and merged after each parallel loop. */
struct LocalStats {
    uint64_t acts = 0;
    uint64_t hits = 0;
    uint64_t skippedElems = 0;
    uint64_t performedElems = 0;
    uint64_t cacheHits = 0;
    uint64_t localHits = 0;  // claims found in the thread's own recent-claim cache (no shared table probe)
    uint64_t frozenHits = 0;  // claims found in the table of finished queries
    uint64_t tableHits = 0;   // claims found in the running query's table without its lock
    uint64_t layoutIds = 0;  // payload sets identified by a set-layout frozen set id
    // fingerprint mode: how each payload set got its id
    uint64_t fpTable = 0;  // full set read from the fingerprint table (no scan of the set)
    uint64_t fpScan = 0;   // full set scanned (route not in the table, or no table)
    uint64_t fpGroup = 0;  // payload-delta route group summed
    // audit (SOUFFLE_BATCH_SKIP_FP_AUDIT=1): what decided each skip, checked against exact set ids
    uint64_t auSame = 0;    // skip: the claim was made with the same source (same route, same size)
    uint64_t auCross = 0;   // skip: the claim came from another source, matched by fingerprint
    uint64_t auFalse = 0;   // skip with an equal fingerprint but an unequal set (would be wrong)
    uint64_t auUnres = 0;   // skip whose claim record was not found
    uint64_t auTableBad = 0;  // fingerprint table entry differs from a fresh scan of the set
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
    // recent claims of this thread in this query (Rule::claim): direct-mapped, owned via ccOwn
    void* cc = nullptr;
    std::size_t ccMask = 0;
    std::shared_ptr<void> ccOwn;
    LocalStats st;
    // audit mode: exact set id and source of the set about to be claimed
    uint64_t auExact = 0;
    uint64_t auSrc = 0;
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

/**
 * Work item: edges with ordinals [lo, hi) of the route group with rows [b, e), run on the rows
 * [rb, re). role 0: the item claims its own edges (rb, re = b, e). A group split by rows as well
 * has one edge per item: the item with the first rows (role 1, the leader) claims the edge and posts
 * the decision in slot dec of the query's ClaimDecisions, the items with the other rows (role 2)
 * wait for it, so the edge is claimed once and its rows run in all pieces or in none.
 */
struct SliceTask {
    std::size_t b, e, lo, hi;
    std::size_t rb, re;
    uint32_t role, dec;
};

/** The claim decisions of the leaders of row-split items of one query (0 = pending, 1 = run, 2 = skip). */
struct ClaimDecisions {
    std::unique_ptr<std::atomic<uint8_t>[]> d;
    void reset(std::size_t n) {
        d.reset();
        if (n == 0) {
            return;
        }
        d = std::make_unique<std::atomic<uint8_t>[]>(n);
        for (std::size_t i = 0; i < n; i++) {
            d[i].store(0, std::memory_order_relaxed);
        }
    }
};

/** A leader posts its claim decision. */
inline void postClaim(ClaimDecisions& cd, const SliceTask& t, bool run) {
    if (t.role == 1) {
        cd.d[t.dec].store(run ? 1 : 2, std::memory_order_release);
    }
}

/**
 * A follower waits for its leader's decision. The leader comes earlier in the dynamic loop, which
 * hands out items in order, so a running thread already holds it and posts without waiting itself.
 */
inline bool awaitClaim(const ClaimDecisions& cd, const SliceTask& t) {
    uint8_t v;
    std::size_t spins = 0;
    while ((v = cd.d[t.dec].load(std::memory_order_acquire)) == 0) {
        if (++spins < 4096) {
#if defined(__x86_64__) || defined(__i386__)
            __builtin_ia32_pause();
#endif
        } else {
            std::this_thread::yield();
        }
    }
    return v == 1;
}

/**
 * SOUFFLE_BATCH_SKIP_ROW_SPLIT=0: no row pieces (a group's items partition its edges only, as before).
 * Otherwise a heavy group with fewer edges than the pieces its weight asks for is split by rows too,
 * into pieces of at least SOUFFLE_BATCH_SKIP_ROW_PIECE rows (default 32). kafka-ci, 64 threads:
 * payload-delta queries of a few route groups of thousands of rows and one edge each ran on one
 * thread per group (part_1080: 1.06 s of wall on 4.9 thread-s of work).
 */
inline std::size_t rowPieceMin() {
    static const std::size_t v = [] {
        const char* e = std::getenv("SOUFFLE_BATCH_SKIP_ROW_SPLIT");
        if (e != nullptr && std::strcmp(e, "0") == 0) {
            return std::size_t(0);
        }
        const char* p = std::getenv("SOUFFLE_BATCH_SKIP_ROW_PIECE");
        return p != nullptr ? std::max<std::size_t>(1, std::strtoull(p, nullptr, 10)) : std::size_t(32);
    }();
    return v;
}

/**
 * Split route groups into work items of about equal weight (rows x edges), so that one heavy group
 * does not hold up a parallel loop. A group's slices partition its edges; a heavy group with few
 * edges is also split by rows (see SliceTask, rowPieceMin).
 */
inline void planSlices(const std::vector<std::vector<GroupTask>>& groups, std::vector<SliceTask>& tasks,
        std::size_t threads, ClaimDecisions* decisions = nullptr) {
    tasks.clear();
    uint64_t total = 0;
    for (const auto& v : groups) {
        for (const auto& g : v) {
            total += static_cast<uint64_t>(g.e - g.b) * g.n;
        }
    }
    const uint64_t target = total / (threads * 16 + 1) + 1;
    const std::size_t pieceMin = decisions != nullptr ? rowPieceMin() : 0;
    uint32_t nDec = 0;
    for (const auto& v : groups) {
        for (const auto& g : v) {
            const uint64_t w = static_cast<uint64_t>(g.e - g.b) * g.n;
            const uint64_t want = w / target + 1;
            const std::size_t rows = g.e - g.b;
            std::size_t r = 1;
            if (pieceMin != 0 && want > g.n) {
                r = static_cast<std::size_t>(std::min<uint64_t>((want + g.n - 1) / g.n, rows / pieceMin));
            }
            if (r <= 1) {
                const auto k = static_cast<std::size_t>(std::min<uint64_t>(want, g.n));
                for (std::size_t j = 0; j < k; j++) {
                    tasks.push_back(SliceTask{g.b, g.e, j * g.n / k, (j + 1) * g.n / k, g.b, g.e, 0, 0});
                }
                continue;
            }
            for (std::size_t j = 0; j < g.n; j++) {
                const uint32_t d = nDec++;
                for (std::size_t p = 0; p < r; p++) {
                    tasks.push_back(SliceTask{g.b, g.e, j, j + 1, g.b + p * rows / r, g.b + (p + 1) * rows / r,
                            p == 0 ? 1u : 2u, d});
                }
            }
        }
    }
    if (decisions != nullptr) {
        decisions->reset(nDec);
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
        const char* fe = std::getenv("SOUFFLE_BATCH_SKIP_FP");
        fp = !(fe != nullptr && std::strcmp(fe, "0") == 0);
        const char* fa = std::getenv("SOUFFLE_BATCH_SKIP_FP_AUDIT");
        auditOn = fp && fa != nullptr && std::strcmp(fa, "0") != 0;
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
        aloneMinRows = static_cast<uint64_t>(envD("SOUFFLE_BATCH_SKIP_ALONE_MIN_ROWS", 512));
        const char* mh = std::getenv("SOUFFLE_BATCH_SKIP_MIN_HIT");
        minHit = mh != nullptr ? std::strtod(mh, nullptr) : 0.50;
        const char* lc = std::getenv("SOUFFLE_BATCH_SKIP_LOCAL");
        const unsigned long lb = lc != nullptr ? std::strtoul(lc, nullptr, 10) : 16;
        localMax = lb == 0 ? 0 : std::size_t(1) << std::min<unsigned long>(std::max<unsigned long>(lb, 6), 24);
        const char* ps = std::getenv("SOUFFLE_BATCH_SKIP_STATS");
        printStats = ps != nullptr && std::strcmp(ps, "0") != 0;
        const char* tr = std::getenv("SOUFFLE_BATCH_SKIP_TRACE");
        trace = tr != nullptr && std::strcmp(tr, "0") != 0;
        BS_PROF(noSkip = std::getenv("SOUFFLE_BATCH_SKIP_PROF_NOSKIP") != nullptr;)
        if (!on.load()) {
            decided.store(2);  // switched off at run time: never probe
            freed = true;
        } else if (!table) {
            // the running-query claim table (128 KB: 1024 shards of two cache lines): only while the loop of the rule runs
            table = std::make_unique<TShard[]>(TSHARDS);
        }
        if (auditOn && !auditMap) {
            auditMap = std::make_unique<AuditShard[]>(TSHARDS);
        }
    }

    /**
     * Fingerprint mode (default; SOUFFLE_BATCH_SKIP_FP=0 = the exact intern table): a payload set's id
     * is its 128-bit order-independent fingerprint and size (fpRef). No rows are stored or sorted.
     */
    bool fpMode() const {
        return fp;
    }

    /** Audit mode (SOUFFLE_BATCH_SKIP_FP_AUDIT=1, fingerprint mode only): check every skip against exact ids. */
    bool audit() const {
        return auditOn;
    }

    /** Queries of the rule so far (a payload-delta set's source includes it: deltas of one route differ). */
    uint64_t queryNo() const {
        return queries;
    }

    /** Audit mode: exact id of the set in rows (reordered) and its source, for the next claims of loc. */
    template <std::size_t R>
    void auditSet(Local<W, R>& loc, std::vector<std::array<RamDomain, W>>& rows, uint64_t src) {
        std::sort(rows.begin(), rows.end());
        const SetRef e = internExact(rows);
        loc.auExact = e.a;
        loc.auSrc = src;
    }

    /** Audit mode: a fingerprint table entry disagreed with a fresh scan. */
    template <std::size_t R>
    void auditTableBad(Local<W, R>& loc) {
        loc.st.auTableBad++;
    }

    bool active() const {
        return on.load(std::memory_order_relaxed);
    }

    /** SOUFFLE_BATCH_SKIP_STATS is set. */
    bool statsOn() const {
        return printStats;
    }

    /**
     * Whether this query runs the skipping form. Before the rule has minActs activations, a
     * payload-delta query (which groups its whole delta before the first claim) with more than
     * probeMaxRows outer tuples runs plain: a rule that never skips would otherwise pay the grouping of
     * a huge delta before the in-query check can stop it. Edge-delta queries keep the plain loop order
     * and stop claiming as soon as the in-query check fires, so they always may skip.
     * A payload-delta query with fewer than aloneMinRows outer tuples runs plain too: its skipping form
     * runs alone (a parallel region of its own before the rule group), and a few groups of heavy rows
     * kept most of the team waiting (kafka-ci, 64 threads: one such rule, 316 regions, about 1.1 s of
     * wall time on 7 thread-s of work); the plain form runs in the group, where its loop splits.
     */
    bool useSkip(bool payloadOuter, std::size_t outerSize) const {
        if (!active()) {
            return false;
        }
        if (payloadOuter && outerSize < aloneMinRows) {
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
        return internExactHashed(rows, a, b);
    }

    /** Exact id of the set in rows (rows must be sorted). */
    SetRef internExact(const std::vector<std::array<RamDomain, W>>& rows) {
        uint64_t a = 0x243f6a8885a308d3ULL ^ rows.size();
        uint64_t b = 0x13198a2e03707344ULL + rows.size() * 0x9e3779b97f4a7c15ULL;
        for (const auto& r : rows) {
            for (std::size_t i = 0; i < W; i++) {
                const uint64_t v = word(r[i]);
                a = mix64(a ^ v);
                b = mix64(b + (v ^ 0xa4093822299f31d0ULL));
            }
        }
        return internExactHashed(rows, a, b);
    }

    SetRef internExactHashed(const std::vector<std::array<RamDomain, W>>& rows, uint64_t a, uint64_t b) {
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
        const std::size_t t = static_cast<std::size_t>(h >> (64 - TSHARD_BITS));
        // the thread's own recent claims: a pair this thread claimed (or found claimed) earlier in this
        // query is in the target table or the frozen table, so it is skipped without touching them.
        // Lines of the shared shards are written by every thread; this cache is private.
        Slot* cs = nullptr;
        if (localMax != 0 && !auditOn) {
            cs = localSlot(loc, h);
            if (cs->h == h && cs->k == k) {
                loc.st.localHits++;
                inserted = false;
                cs = nullptr;
                goto counted;
            }
        }
        if (frozen.contains(k, h)) {
            inserted = false;
            loc.st.frozenHits++;
            if (auditOn) {
                auditCheck(t, k, loc, n);
            }
        } else if (!auditOn && table[t].find(k, h)) {
            // claimed earlier in this query (by any thread): found without the shard lock, so the
            // shard's line is only read and stays shared between the threads that probe it
            inserted = false;
            loc.st.tableHits++;
        } else {
            TShard& sh = table[t];
            BS_PROF(const uint64_t t0 = nowNs();)
            sh.lk.lock();
            BS_PROF(loc.st.claimWaitNs += nowNs() - t0;)
            inserted = sh.insert(k, h);
            if (inserted && sh.n == 1) {
                // first claim of this shard in the query: endQuery visits only listed shards
                touched[touchedCount.fetch_add(1, std::memory_order_relaxed)] = static_cast<uint16_t>(t);
            }
            if (auditOn) {
                // under the shard lock, so a later hit on this claim always finds its record
                if (inserted) {
                    std::lock_guard<std::mutex> g(auditMap[t].m);
                    auditMap[t].recs.emplace(k, AuditRec{loc.auExact, loc.auSrc, n});
                } else {
                    auditCheck(t, k, loc, n);
                }
            }
            sh.lk.unlock();
        }
        if (cs != nullptr) {
            cs->h = h;
            cs->k = k;
        }
    counted:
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
        st.localHits += loc.st.localHits;
        st.frozenHits += loc.st.frozenHits;
        st.tableHits += loc.st.tableHits;
        st.layoutIds += loc.st.layoutIds;
        st.fpTable += loc.st.fpTable;
        st.fpScan += loc.st.fpScan;
        st.fpGroup += loc.st.fpGroup;
        st.auSame += loc.st.auSame;
        st.auCross += loc.st.auCross;
        st.auFalse += loc.st.auFalse;
        st.auUnres += loc.st.auUnres;
        st.auTableBad += loc.st.auTableBad;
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
            if (table && nTouched > 0) {
                freeze(nTouched);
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
    static constexpr std::size_t LOCAL_MIN = 64;     // recent-claim cache slots per thread, first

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
    /**
     * Hash of a claimed pair: one multiply per 64 bits of input and one final mix64 (a full mix64 per
     * column was most of the cost of a claim). Only the speed depends on it: tables compare whole keys.
     */
    struct KeyHash {
        std::size_t operator()(const Key& x) const {
            constexpr uint64_t M = 0x9fb21c651e98df25ULL;
            uint64_t h = (x.s.a * 0xd6e8feb86659fd93ULL) ^ x.s.b;
            std::size_t i = 0;
            if constexpr (sizeof(RamDomain) == 4) {
                for (; i + 1 < K; i += 2) {
                    h = (h ^ (word(x.k[i]) | (word(x.k[i + 1]) << 32))) * M;
                    h ^= h >> 32;
                }
            }
            for (; i < K; i++) {
                h = (h ^ word(x.k[i])) * M;
                h ^= h >> 32;
            }
            return static_cast<std::size_t>(mix64(h));
        }
    };
    /** A claimed pair with its hash (0 = empty slot); one cache line for K <= 2 (hash next to key). */
    struct Slot {
        uint64_t h;
        Key k;
    };

    /**
     * The thread's recent-claim cache slot for hash h. Starts small and grows with the thread's
     * claims in the query (a loop with few activations does not pay for a large table).
     */
    template <std::size_t R>
    Slot* localSlot(Local<W, R>& loc, uint64_t h) const {
        const uint64_t a = loc.st.acts;
        if (loc.cc == nullptr || (loc.ccMask < localMax - 1 && a > 4 * (loc.ccMask + 1))) {
            const std::size_t cap = loc.cc == nullptr ? std::min(LOCAL_MIN, localMax) : std::min(localMax, 4 * (loc.ccMask + 1));
            std::shared_ptr<Slot[]> p(new Slot[cap]());
            loc.ccOwn = p;
            loc.cc = p.get();
            loc.ccMask = cap - 1;
        }
        return static_cast<Slot*>(loc.cc) + (static_cast<std::size_t>(h ^ (h >> 29)) & loc.ccMask);
    }

    /**
     * One shard of the target table: open addressing, slot hash 0 = empty. Writers hold lk and make
     * ver odd while they change the slots. find() reads without the lock and is exact: it answers
     * only when ver was even and unchanged around the probe. Arrays replaced by a growth stay
     * allocated until reset() (end of the query), so a reader never touches freed memory.
     * Slot words a reader may see while a writer stores them are accessed with relaxed atomics
     * (no data race in the C++ model; same machine code on x86-64). The reader fields (ver, slots,
     * cap) sit on their own cache line, apart from the writer-only lk, n and arrays, so lock
     * traffic and n updates do not invalidate the line readers probe.
     */
    struct alignas(64) TShard {
        // reader line
        std::atomic<uint32_t> ver{0};
        std::atomic<Slot*> slots{nullptr};
        std::atomic<std::size_t> cap{0};
        // writer line (under lk only)
        alignas(64) SpinLock lk;
        std::size_t n = 0;
        std::vector<std::unique_ptr<Slot[]>> arrays;  // arrays.back() is `slots`, the others retired

        /** Key compare with relaxed atomic loads (the slot may be written concurrently; ver decides). */
        static bool eqRelaxed(const Key& x, const Key& k) {
            for (std::size_t j = 0; j < K; j++) {
                if (__atomic_load_n(&x.k[j], __ATOMIC_RELAXED) != k.k[j]) {
                    return false;
                }
            }
            return __atomic_load_n(&x.s.a, __ATOMIC_RELAXED) == k.s.a &&
                   __atomic_load_n(&x.s.b, __ATOMIC_RELAXED) == k.s.b;
        }

        /** True if (k, h) is in the shard for sure; false if absent or a writer got in the way. */
        bool find(const Key& k, uint64_t h) const {
            const uint32_t v = ver.load(std::memory_order_acquire);
            if ((v & 1) != 0) {
                return false;
            }
            // cap before slots (grow() stores them in the other order): the array read has at least c slots
            const std::size_t c = cap.load(std::memory_order_acquire);
            const Slot* sl = slots.load(std::memory_order_acquire);
            if (c == 0) {
                return false;
            }
            const std::size_t mask = c - 1;
            bool hit = false;
            std::size_t i = static_cast<std::size_t>(h) & mask;
            for (std::size_t probes = 0; probes < c; probes++) {
                const uint64_t sh = __atomic_load_n(&sl[i].h, __ATOMIC_RELAXED);
                if (sh == 0) {
                    break;
                }
                if (sh == h && eqRelaxed(sl[i].k, k)) {
                    hit = true;
                    break;
                }
                i = (i + 1) & mask;
            }
            std::atomic_thread_fence(std::memory_order_acquire);
            return hit && ver.load(std::memory_order_relaxed) == v;
        }

        /** Under lk: insert (k, h); false if it is there already. */
        bool insert(const Key& k, uint64_t h) {
            std::size_t c = cap.load(std::memory_order_relaxed);
            Slot* sl = slots.load(std::memory_order_relaxed);
            if (sl != nullptr) {
                const std::size_t mask = c - 1;
                std::size_t i = static_cast<std::size_t>(h) & mask;
                while (sl[i].h != 0) {
                    if (sl[i].h == h && sl[i].k == k) {
                        return false;
                    }
                    i = (i + 1) & mask;
                }
                if (2 * (n + 1) <= c) {
                    write(sl[i], k, h);
                    n++;
                    return true;
                }
            }
            grow();
            c = cap.load(std::memory_order_relaxed);
            sl = slots.load(std::memory_order_relaxed);
            std::size_t i = static_cast<std::size_t>(h) & (c - 1);
            while (sl[i].h != 0) {
                i = (i + 1) & (c - 1);
            }
            write(sl[i], k, h);
            n++;
            return true;
        }

        /** Under lk: fill the empty slot e with (k, h), with ver odd meanwhile. */
        void write(Slot& e, const Key& k, uint64_t h) {
            ver.store(ver.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_release);
            for (std::size_t j = 0; j < K; j++) {
                __atomic_store_n(&e.k.k[j], k.k[j], __ATOMIC_RELAXED);
            }
            __atomic_store_n(&e.k.s.a, k.s.a, __ATOMIC_RELAXED);
            __atomic_store_n(&e.k.s.b, k.s.b, __ATOMIC_RELAXED);
            __atomic_store_n(&e.h, h, __ATOMIC_RELAXED);
            ver.store(ver.load(std::memory_order_relaxed) + 1, std::memory_order_release);
        }

        /** Under lk: a new array of twice the slots; the old one is kept (readers may still probe it). */
        void grow() {
            const std::size_t oc = cap.load(std::memory_order_relaxed);
            const Slot* old = slots.load(std::memory_order_relaxed);
            const std::size_t nc = oc == 0 ? 16 : 2 * oc;
            std::unique_ptr<Slot[]> a(new Slot[nc]());
            Slot* ns = a.get();
            for (std::size_t j = 0; j < oc; j++) {
                const Slot& e = old[j];
                if (e.h != 0) {
                    std::size_t i = static_cast<std::size_t>(e.h) & (nc - 1);
                    while (ns[i].h != 0) {
                        i = (i + 1) & (nc - 1);
                    }
                    ns[i] = e;
                }
            }
            arrays.push_back(std::move(a));
            ver.store(ver.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_release);
            slots.store(ns, std::memory_order_release);
            cap.store(nc, std::memory_order_release);
            ver.store(ver.load(std::memory_order_relaxed) + 1, std::memory_order_release);
        }

        /** The current slots, for a walk outside the parallel region. */
        const Slot* begin() const {
            return slots.load(std::memory_order_relaxed);
        }
        const Slot* end() const {
            return begin() + cap.load(std::memory_order_relaxed);
        }

        /** Outside the parallel region: empty the shard and free its arrays. */
        void reset() {
            std::vector<std::unique_ptr<Slot[]>>().swap(arrays);
            slots.store(nullptr, std::memory_order_relaxed);
            cap.store(0, std::memory_order_relaxed);
            n = 0;
        }
    };
    static_assert(sizeof(TShard) == 128, "TShard: one reader line + one writer line");

    /**
     * Claims of finished queries: open addressing, read without locks during a query. The table is
     * cut into TSHARDS regions of equal size, one per shard of the target table (the same top bits
     * of the hash pick both), so the claims of one target shard go into one region only: endQuery
     * moves the shards of a large query in parallel, and a growth rehashes the regions in parallel.
     */
    struct Frozen {
        /** Raw slot memory: Slot is an implicit-lifetime type, and a slot is empty while h == 0. */
        struct RawDelete {
            void operator()(Slot* p) const {
                ::operator delete(static_cast<void*>(p));
            }
        };
        std::unique_ptr<Slot, RawDelete> slots;  // TSHARDS regions of `cap` slots each
        std::size_t cap = 0;        // slots per region (power of two; 0 = empty)
        std::size_t n = 0;          // claims in all regions
        std::vector<uint32_t> cnt;  // claims per region
        static std::size_t region(uint64_t h) {
            return static_cast<std::size_t>(h >> (64 - TSHARD_BITS));
        }
        bool contains(const Key& k, uint64_t h) const {
            if (cap == 0) {
                return false;
            }
            const std::size_t mask = cap - 1;
            const Slot* r = slots.get() + region(h) * cap;
            std::size_t i = static_cast<std::size_t>(h) & mask;
            while (r[i].h != 0) {
                if (r[i].h == h && r[i].k == k) {
                    return true;
                }
                i = (i + 1) & mask;
            }
            return false;
        }
        /** Inserts into region t (h maps to t); the region has room. */
        void put(std::size_t t, const Key& k, uint64_t h) {
            const std::size_t mask = cap - 1;
            Slot* r = slots.get() + t * cap;
            std::size_t i = static_cast<std::size_t>(h) & mask;
            while (r[i].h != 0) {
                i = (i + 1) & mask;
            }
            r[i].h = h;
            r[i].k = k;
            cnt[t]++;
        }
        /**
         * Regions of c slots each; the claims are rehashed region by region, in parallel if par.
         * Every region is emptied (h = 0) by the thread that refills it: a serial fill of the
         * new array (TSHARDS x c slots) kept the other threads waiting while the table grew
         * (spring-2objH, 64 threads: about 0.45 s of the main thread alone). A big new array
         * is emptied in parallel even when there are few claims to move (env
         * SOUFFLE_BATCH_SKIP_FREEZE_SERIAL=1: one serial fill, as before).
         */
        void resize(std::size_t c, bool par) {
            std::unique_ptr<Slot, RawDelete> old(std::move(slots));
            const std::size_t oc = cap;
            slots.reset(static_cast<Slot*>(::operator new(TSHARDS * c * sizeof(Slot))));
            cap = c;
            if (cnt.empty()) {
                cnt.assign(TSHARDS, 0);
            }
            auto move = [&](std::size_t t) {
                Slot* r = slots.get() + t * c;
                for (std::size_t i = 0; i < c; i++) {
                    r[i].h = 0;
                }
                cnt[t] = 0;
                if (oc == 0) {
                    return;
                }
                for (std::size_t i = t * oc; i < (t + 1) * oc; i++) {
                    if (old.get()[i].h != 0) {
                        put(t, old.get()[i].k, old.get()[i].h);
                    }
                }
            };
            const bool parFill = !serialFill() && teamAvailable() && TSHARDS * c * sizeof(Slot) >= (std::size_t(4) << 20);
            if (par || parFill) {
#ifdef _OPENMP
#pragma omp parallel for schedule(dynamic, 16) num_threads(roundTeam())
#endif
                for (std::size_t t = 0; t < TSHARDS; t++) {
                    move(t);
                }
            } else {
                for (std::size_t t = 0; t < TSHARDS; t++) {
                    move(t);
                }
            }
        }
        static bool serialFill() {
            static const bool v = [] {
                const char* e = std::getenv("SOUFFLE_BATCH_SKIP_FREEZE_SERIAL");
                return e != nullptr && std::string(e) == "1";
            }();
            return v;
        }
        void reset() {
            slots.reset();
            std::vector<uint32_t>().swap(cnt);
            cap = 0;
            n = 0;
        }
    };
    Frozen frozen;

    /** Claims, at least, that endQuery moves or rehashes with the whole team (it runs outside parallel regions). */
    static constexpr std::size_t FREEZE_PAR_MIN = 8192;

    static bool teamAvailable() {
#ifdef _OPENMP
        return omp_get_max_threads() > 1 && omp_in_parallel() == 0;
#else
        return false;
#endif
    }

    /** Moves the claims of the touched target shards into the frozen table and empties the shards. */
    void freeze(std::size_t nTouched) {
        // room first: every region stays at most half full after the move
        std::size_t total = 0;
        std::size_t c = std::max<std::size_t>(frozen.cap, 16);
        for (std::size_t j = 0; j < nTouched; j++) {
            const std::size_t t = touched[j];
            const std::size_t have = frozen.cnt.empty() ? 0 : frozen.cnt[t];
            total += table[t].n;
            while (2 * (have + table[t].n) > c) {
                c *= 2;
            }
        }
        const bool team = teamAvailable();
        if (c != frozen.cap) {
            frozen.resize(c, team && frozen.n >= FREEZE_PAR_MIN);
        }
        auto move = [&](std::size_t j) {
            const std::size_t t = touched[j];
            TShard& sh = table[t];
            for (const Slot& e : sh) {
                if (e.h != 0) {
                    frozen.put(t, e.k, e.h);
                }
            }
            sh.reset();
        };
        if (team && total >= FREEZE_PAR_MIN) {
#ifdef _OPENMP
#pragma omp parallel for schedule(dynamic, 4) num_threads(roundTeam())
#endif
            for (std::size_t j = 0; j < nTouched; j++) {
                move(j);
            }
        } else {
            for (std::size_t j = 0; j < nTouched; j++) {
                move(j);
            }
        }
        frozen.n += total;
    }

    /** Audit mode: per claim, the exact set id and source it was made with. */
    struct AuditRec {
        uint64_t exact, src;
        std::size_t n;
    };
    struct AuditShard {
        std::mutex m;
        std::unordered_map<Key, AuditRec, KeyHash> recs;
    };
    std::unique_ptr<AuditShard[]> auditMap;

    template <std::size_t R>
    void auditCheck(std::size_t t, const Key& k, Local<W, R>& loc, std::size_t n) {
        std::lock_guard<std::mutex> g(auditMap[t].m);
        auto it = auditMap[t].recs.find(k);
        if (it == auditMap[t].recs.end()) {
            loc.st.auUnres++;
        } else if (it->second.exact != loc.auExact) {
            loc.st.auFalse++;
        } else if (it->second.src == loc.auSrc && it->second.n == n) {
            loc.st.auSame++;
        } else {
            loc.st.auCross++;
        }
    }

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
        for (std::size_t t = 0; auditMap && t < TSHARDS; t++) {
            std::unordered_map<Key, AuditRec, KeyHash>().swap(auditMap[t].recs);
        }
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
                "cache_hits=%llu local_hits=%llu layout_ids=%llu queries=%llu exact=%d\n  sets: lookups=%llu found=%llu collisions=%llu "
                "stored=%llu rows=%llu (%.1f MB) keys=%llu\n",
                when, name.c_str(), (unsigned long long)st.acts, (unsigned long long)st.hits,
                st.acts ? 100.0 * st.hits / st.acts : 0.0, (unsigned long long)elems,
                (unsigned long long)st.skippedElems, elems ? 100.0 * st.skippedElems / elems : 0.0,
                (unsigned long long)st.cacheHits, (unsigned long long)st.localHits, (unsigned long long)st.layoutIds, (unsigned long long)queries, exact ? 1 : 0,
                (unsigned long long)lookups, (unsigned long long)found, (unsigned long long)collisions,
                (unsigned long long)nsets, (unsigned long long)nrows,
                nrows * sizeof(std::array<RamDomain, W>) / 1e6, (unsigned long long)nkeys);
        std::fprintf(stderr, "  claims: local_hits=%llu frozen_hits=%llu table_hits_unlocked=%llu locked=%llu\n",
                (unsigned long long)st.localHits, (unsigned long long)st.frozenHits, (unsigned long long)st.tableHits,
                (unsigned long long)(st.acts - st.localHits - st.frozenHits - st.tableHits));
        std::fprintf(stderr, "  fp: mode=%d table=%llu scan=%llu group=%llu\n", fp ? 1 : 0,
                (unsigned long long)st.fpTable, (unsigned long long)st.fpScan, (unsigned long long)st.fpGroup);
        if (auditOn) {
            std::fprintf(stderr,
                    "  audit: skips same_source=%llu cross_source=%llu false=%llu unresolved=%llu table_bad=%llu\n",
                    (unsigned long long)st.auSame, (unsigned long long)st.auCross, (unsigned long long)st.auFalse,
                    (unsigned long long)st.auUnres, (unsigned long long)st.auTableBad);
        }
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
    std::size_t localMax = 65536;  // recent-claim cache slots per thread at most (SOUFFLE_BATCH_SKIP_LOCAL; 0 = off)
    bool fp = true;         // SOUFFLE_BATCH_SKIP_FP (default on): fingerprint set ids
    bool auditOn = false;   // SOUFFLE_BATCH_SKIP_FP_AUDIT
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
    uint64_t aloneMinRows = 512;
    double recentElems = 0, recentSkipped = 0;
    double minHit = 0.50;
    uint64_t queries = 0;
    uint64_t disabledAt = 0;
};

/**
 * Fingerprint table of one rule (fingerprint mode, docs/batch-skip.md): route -> (fingerprint, size)
 * of the route's payload set in the full payload relation. Used when the payload relation is a plain
 * B-tree relation and the lookup binds exactly the route columns.
 *
 * An entry is made on the first cache miss of its route, from one scan of the set, and from then on
 * kept equal to the set: within one fixpoint the full relation only grows, and every tuple that
 * enters it is in the delta of the next iteration, which the generated code passes to add() at the
 * top of the iteration (before any query reads the relation). Tuples of a delta are new to the
 * relation (the semi-naive head check), so add() counts each tuple once. A relation that the loop
 * does not change needs no updates. Equal (route, size) therefore means an equal set.
 */
template <std::size_t R, std::size_t W>
class FpTable {
public:
    using RouteT = std::array<RamDomain, R>;

    FpTable() = default;
    FpTable(const FpTable&) = delete;
    FpTable& operator=(const FpTable&) = delete;

    /** Before the loop: on only in fingerprint mode. */
    void begin(bool enable) {
        clear();
        peakEntries = peakBytes = 0;
        on = enable;
        if (on && !sh) {
            sh = std::make_unique<Shard[]>(SHARDS);
        }
    }

    bool enabled() const {
        return on;
    }

    bool empty() const {
        return count.load(std::memory_order_relaxed) == 0;
    }

    /** The route's set id and size, if the route has an entry. */
    bool get(const RouteT& r, SetRef& ref, std::size_t& n) {
        const uint64_t h = hashOf(r);
        Shard& s = sh[h >> (64 - BITS)];
        s.lk.lock();
        const Slot* x = s.find(r, h);
        if (x != nullptr) {
            n = x->n;
            ref = fpRef(FpAcc{x->a, x->b, x->n});
        }
        s.lk.unlock();
        return x != nullptr;
    }

    /** A new entry from a scan of the whole set (another thread may have made it meanwhile). */
    void put(const RouteT& r, const FpAcc& f) {
        if (f.n == 0 || f.n >= UINT32_MAX) {
            return;
        }
        const uint64_t h = hashOf(r);
        Shard& s = sh[h >> (64 - BITS)];
        s.lk.lock();
        if (s.find(r, h) == nullptr) {
            Slot& x = s.slotFor(r, h);
            x.k = r;
            x.a = f.a;
            x.b = f.b;
            x.n = static_cast<uint32_t>(f.n);
            s.used++;
            count.fetch_add(1, std::memory_order_relaxed);
        }
        s.lk.unlock();
    }

    /** A tuple entered the relation: update its route's entry, if any. */
    void add(const RouteT& r, const RowFp& v) {
        const uint64_t h = hashOf(r);
        Shard& s = sh[h >> (64 - BITS)];
        s.lk.lock();
        Slot* x = s.find(r, h);
        if (x != nullptr) {
            x->a += v.a;
            x->b += v.b;
            if (++x->n == UINT32_MAX) {
                s.erase(x);
                count.fetch_sub(1, std::memory_order_relaxed);
            }
        }
        s.lk.unlock();
    }

    /** Top of a loop iteration (serial): record the size for the statistics. */
    void note() {
        const std::size_t e = count.load(std::memory_order_relaxed);
        if (e <= peakEntries) {
            return;
        }
        peakEntries = e;
        std::size_t bytes = 0;
        for (std::size_t i = 0; sh && i < SHARDS; i++) {
            bytes += sh[i].slots.capacity() * sizeof(Slot);
        }
        peakBytes = std::max(peakBytes, bytes);
    }

    /** Drop all entries (the rule stopped skipping: entries would not be kept up to date). */
    void clear() {
        if (empty()) {
            return;
        }
        note();
        for (std::size_t i = 0; sh && i < SHARDS; i++) {
            std::vector<Slot>().swap(sh[i].slots);
            sh[i].used = 0;
        }
        count.store(0, std::memory_order_relaxed);
    }

    void finish(const char* name, bool print) {
        note();
        if (print && on) {
            std::fprintf(stderr, "batch-skip-fp-table [%s] peak_entries=%llu peak_MB=%.1f slot_B=%zu\n", name,
                    (unsigned long long)peakEntries, peakBytes / 1e6, sizeof(Slot));
        }
        clear();
        sh.reset();
    }

private:
    static constexpr std::size_t BITS = 10;
    static constexpr std::size_t SHARDS = std::size_t(1) << BITS;

    struct Slot {
        uint64_t a, b;
        RouteT k;
        uint32_t n;  // 0: empty slot
    };

    struct alignas(64) Shard {
        SpinLock lk;
        std::vector<Slot> slots;
        std::size_t used = 0;

        Slot* find(const RouteT& r, uint64_t h) {
            if (slots.empty()) {
                return nullptr;
            }
            const std::size_t mask = slots.size() - 1;
            for (std::size_t i = static_cast<std::size_t>(h) & mask;; i = (i + 1) & mask) {
                Slot& x = slots[i];
                if (x.n == 0) {
                    return nullptr;
                }
                if (x.k == r) {
                    return &x;
                }
            }
        }

        /** An empty slot for r (r is absent); grows at 3/4 load. */
        Slot& slotFor(const RouteT& r, uint64_t h) {
            if (4 * (used + 1) > 3 * slots.size()) {
                grow();
            }
            const std::size_t mask = slots.size() - 1;
            std::size_t i = static_cast<std::size_t>(h) & mask;
            while (slots[i].n != 0) {
                i = (i + 1) & mask;
            }
            (void)r;
            return slots[i];
        }

        void grow() {
            std::vector<Slot> old;
            old.swap(slots);
            slots.assign(old.empty() ? 16 : 2 * old.size(), Slot{0, 0, RouteT{}, 0});
            const std::size_t mask = slots.size() - 1;
            for (const Slot& x : old) {
                if (x.n != 0) {
                    std::size_t i = static_cast<std::size_t>(hashOf(x.k)) & mask;
                    while (slots[i].n != 0) {
                        i = (i + 1) & mask;
                    }
                    slots[i] = x;
                }
            }
        }

        /** Remove x (linear probing: re-place the rest of its cluster). */
        void erase(Slot* x) {
            const std::size_t mask = slots.size() - 1;
            std::size_t i = static_cast<std::size_t>(x - slots.data());
            slots[i].n = 0;
            used--;
            for (std::size_t j = (i + 1) & mask; slots[j].n != 0; j = (j + 1) & mask) {
                Slot y = slots[j];
                slots[j].n = 0;
                std::size_t k = static_cast<std::size_t>(hashOf(y.k)) & mask;
                while (slots[k].n != 0) {
                    k = (k + 1) & mask;
                }
                slots[k] = y;
            }
        }
    };

    static uint64_t hashOf(const RouteT& r) {
        uint64_t h = 0x2545f4914f6cdd1dULL;
        for (std::size_t i = 0; i < R; i++) {
            h = mix64(h ^ word(r[i]));
        }
        return h;
    }

    std::unique_ptr<Shard[]> sh;
    std::atomic<std::size_t> count{0};
    std::size_t peakEntries = 0, peakBytes = 0;
    bool on = false;
};

}  // namespace souffle::batchskip
