/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file BulkInsert.h
 *
 * Key-range-partitioned bulk insertion into direct B-tree relations, used by
 * compiled programs for
 *   - merges of one relation into another (e.g. new tuples into the full relation), and
 *   - per-thread insert buffers: rules append tuples to a thread-local vector instead of
 *     inserting into a shared B-tree; the buffers are flushed before the relation is read.
 *
 * Concurrent inserts of many threads into one B-tree are correct but slow on machines
 * with several last-level caches: neighbouring keys come from different threads, so the
 * same leaves are written by threads on different caches. Here the tuples are split into
 * key ranges (splitters sampled in index order), one range per task; each task sorts its
 * range and inserts it with one set of operation hints. Every leaf is then written by one
 * thread, in key order.
 *
 * A relation type takes part through three generated members:
 *   static constexpr std::size_t BulkIndexCount, BulkMasterIndex;
 *   template <class F> void bulkWithIndex(std::size_t k, F&& f);  // f(ind_k, t_comparator_k())
 * Semantics equal the relation's own insert(): a tuple goes into the secondary indexes only
 * if it was new in the master (full-order) index.
 *
 ***********************************************************************/

#pragma once

#include "souffle/utility/RoundTeam.h"

#include "souffle/datastructure/DupFilter.h"
#include "souffle/datastructure/HeadCheck.h"
#include "souffle/utility/ParallelUtil.h"
#include "souffle/utility/Reaper.h"
#include "souffle/datastructure/HybridTraits.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstddef>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace souffle {
namespace bulk {

/**
 * Inserts below this many tuples run on the calling thread, unpartitioned
 * (env SOUFFLE_BULK_MIN, default 1024).
 */
inline std::size_t minParallelTuples() {
    static const std::size_t v = [] {
        const char* e = std::getenv("SOUFFLE_BULK_MIN");
        return e ? static_cast<std::size_t>(std::strtoull(e, nullptr, 10)) : std::size_t(1024);
    }();
    return v;
}

/**
 * Lane buffers of at least this many MB are freed after their tuples were bucketed, instead of
 * keeping their capacity for the next round (env SOUFFLE_BULK_RELEASE_MB, default 64; 0: always
 * keep). A large round otherwise holds a second copy of its tuples in the lanes while the buckets,
 * runs and trees are built, and keeps it for the rest of the loop.
 */
inline std::size_t laneReleaseBytes() {
    static const std::size_t v = [] {
        const char* e = std::getenv("SOUFFLE_BULK_RELEASE_MB");
        const std::size_t mb = e ? static_cast<std::size_t>(std::strtoull(e, nullptr, 10)) : std::size_t(64);
        return mb == 0 ? ~std::size_t(0) : (mb << 20);
    }();
    return v;
}

/** Empties a lane buffer; frees it if it holds at least laneReleaseBytes(). */
template <class V>
void releaseLane(V& v) {
    if (v.capacity() * sizeof(typename V::value_type) >= laneReleaseBytes()) {
        V().swap(v);
    } else {
        v.clear();
    }
}

/**
 * A partitioned insert into an empty master index builds the B-tree bottom-up from the sorted
 * ranges (btree::bulkLoad) instead of inserting tuple by tuple: no locks, no node splits
 * (env SOUFFLE_BULK_LOAD=0: off).
 */
inline bool bulkLoadOn() {
    static const bool v = [] {
        const char* e = std::getenv("SOUFFLE_BULK_LOAD");
        return e == nullptr || std::string(e) != "0";
    }();
    return v;
}

/**
 * Key ranges per thread in a partitioned insert (env SOUFFLE_BULK_SPLIT, default 2): with more
 * ranges than threads, a thread that is done early takes another range.
 */
inline std::size_t rangesPerThread() {
    static const std::size_t v = [] {
        const char* e = std::getenv("SOUFFLE_BULK_SPLIT");
        const std::size_t k = e ? static_cast<std::size_t>(std::strtoull(e, nullptr, 10)) : 2;
        return std::max<std::size_t>(1, std::min<std::size_t>(k, 16));
    }();
    return v;
}

/**
 * Least tuples per key range of a partitioned insert (env SOUFFLE_BULK_RANGE_MIN, default 4096;
 * 0: always rangesPerThread() ranges per thread). An insert of n tuples uses at most n / this many
 * ranges, and an insert of fewer than twice this many runs as one sorted range on its own thread.
 * Every range has a task per phase and bucket vectors per lane and per index (threads x ranges),
 * so an insert of a few thousand tuples split into 2 ranges per thread spent most of its time
 * scheduling tasks and allocating buckets, the more so the more threads.
 */
inline std::size_t rangeMinTuples() {
    static const std::size_t v = [] {
        const char* e = std::getenv("SOUFFLE_BULK_RANGE_MIN");
        return e ? static_cast<std::size_t>(std::strtoull(e, nullptr, 10)) : std::size_t(4096);
    }();
    return v;
}

/**
 * Most key ranges per thread of a big partitioned insert (env SOUFFLE_BULK_BIG_SPLIT, default 8;
 * at most rangesPerThread(): off). The ranges of one insert are sized by a sample, so they differ
 * (on kafka-ci the master phase of a flush of 1.47G tuples in 128 ranges: average range 1.07 s,
 * longest 1.48 s, 46 of 64 threads busy): with 2 ranges per thread the phase waits for the
 * threads that drew the big ones. An insert of n tuples by T threads uses n / (T * m) ranges per
 * thread, between rangesPerThread() and this, with m = SOUFFLE_BULK_BIG_RANGE (default 131072
 * tuples): more ranges cost more bucketing (a deeper splitter search, more bucket vectors), so
 * only inserts of many millions of tuples get them.
 */
inline std::size_t bigRangeMinTuples() {
    static const std::size_t v = [] {
        const char* e = std::getenv("SOUFFLE_BULK_BIG_RANGE");
        const std::size_t k = e ? static_cast<std::size_t>(std::strtoull(e, nullptr, 10)) : 131072;
        return std::max<std::size_t>(k, 1024);
    }();
    return v;
}

/** SOUFFLE_BULK_BIG_SPLIT: see bigRangeMinTuples(). */
inline std::size_t bigRangesPerThread() {
    static const std::size_t v = [] {
        const char* e = std::getenv("SOUFFLE_BULK_BIG_SPLIT");
        const std::size_t k = e ? static_cast<std::size_t>(std::strtoull(e, nullptr, 10)) : 8;
        return std::min<std::size_t>(k, 64);
    }();
    return v;
}

/** Key ranges of a partitioned insert of n tuples (n = 0: unknown) by T threads. */
inline std::size_t rangeCount(std::size_t T, std::size_t n) {
    std::size_t per = rangesPerThread();
    if (n != 0 && T != 0 && bigRangesPerThread() > per) {
        per = std::max(per, std::min(bigRangesPerThread(), n / (T * bigRangeMinTuples())));
    }
    const std::size_t full = std::max<std::size_t>(1, T * per);
    const std::size_t r = rangeMinTuples();
    if (r == 0 || n == 0) {
        return full;
    }
    return std::max<std::size_t>(1, std::min(full, n / r));
}

/**
 * Node fill (percent of capacity) of a bulk load done by a merge (env SOUFFLE_BULK_LOAD_FILL,
 * default 100). A merge into an empty full relation is followed by more merges; nodes with
 * room take their inserts without splits. Flushes always fill the nodes.
 */
inline unsigned mergeLoadFill() {
    static const unsigned v = [] {
        const char* e = std::getenv("SOUFFLE_BULK_LOAD_FILL");
        const unsigned long f = e ? std::strtoul(e, nullptr, 10) : 100;
        return static_cast<unsigned>(std::max<unsigned long>(10, std::min<unsigned long>(100, f)));
    }();
    return v;
}

/** Threads of the current team (1 outside a parallel region). */
inline int teamThreads() {
#ifdef _OPENMP
    return omp_get_num_threads();
#else
    return 1;
#endif
}

inline int threadIndex() {
#ifdef _OPENMP
    return omp_get_thread_num();
#else
    return 0;
#endif
}

/**
 * True outside of any active parallel region. bulk::flush and bulk::merge open their own regions
 * and need their relation to themselves: inside a region (for example from a task of a RuleGroup)
 * other threads may insert into it while a bottom-up build replaces an index.
 */
inline bool outsideParallel() {
#ifdef _OPENMP
    return omp_in_parallel() == 0;
#else
    return true;
#endif
}

/** Abort if called inside a parallel region (out of line and cold: no code in the callers' hot paths). */
[[gnu::noinline, gnu::cold]] inline void requireOutsideParallel(const char* what) {
    if (!outsideParallel()) {
        std::fprintf(stderr, "%s inside a parallel region\n", what);
        std::abort();
    }
}

inline int maxThreads() {
#ifdef _OPENMP
    return omp_get_max_threads();
#else
    return 1;
#endif
}

/**
 * Phase timers (env SOUFFLE_BULK_TIMES=1): wall time of the flushes, merges and clear groups,
 * outermost calls only, printed to stderr at exit.
 */
class Times {
public:
    enum Kind { Flush = 0, Merge = 1, Clear = 2 };

    static bool on() {
        static const bool v = [] {
            const char* e = std::getenv("SOUFFLE_BULK_TIMES");
            return e != nullptr && std::string(e) != "0";
        }();
        return v;
    }

    class Scope {
    public:
        explicit Scope(Kind k) : kind(k), active(on() && depth() == 0) {
            if (active) {
                depth()++;
                t0 = std::chrono::steady_clock::now();
            }
        }
        ~Scope() {
            if (active) {
                const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - t0)
                                        .count();
                Times::get().ns[kind] += static_cast<std::uint64_t>(ns);
                Times::get().calls[kind]++;
                depth()--;
            }
        }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        Kind kind;
        bool active;
        std::chrono::steady_clock::time_point t0;
    };

    ~Times() {
        if (on()) {
            std::fprintf(stderr, "bulk-times: flush=%.3f merge=%.3f clear=%.3f s (calls %llu %llu %llu)\n",
                    static_cast<double>(ns[0]) * 1e-9, static_cast<double>(ns[1]) * 1e-9,
                    static_cast<double>(ns[2]) * 1e-9, static_cast<unsigned long long>(calls[0]),
                    static_cast<unsigned long long>(calls[1]), static_cast<unsigned long long>(calls[2]));
        }
    }

    static Times& get() {
        static Times t;
        return t;
    }

private:
    static int& depth() {
        static int d = 0;  // scopes are opened by the main thread only (outside parallel regions)
        return d;
    }
    std::uint64_t ns[3] = {0, 0, 0};
    std::uint64_t calls[3] = {0, 0, 0};
};

/**
 * Per-operation timers of bulk groups (env SOUFFLE_BULK_OPS=1): for every flush or merge of a
 * Group, keyed by its target (insert buffer or destination relation), the summed wall time, the
 * tuples, and the wall time of the phases of its partitioned insert; for every group, keyed by its
 * first target, its wall time and the summed and the longest operation time. Printed at exit.
 */
class OpTimes {
public:
    static bool on() {
        static const bool v = [] {
            const char* e = std::getenv("SOUFFLE_BULK_OPS");
            return e != nullptr && std::string(e) != "0";
        }();
        return v;
    }
    static constexpr int PH = 6;
    struct Stat {
        std::uint64_t t0 = 0, t1 = 0, tuples = 0;
        std::uint64_t ph[PH] = {};
        int thr = -1;
        std::uint64_t pq[5 * 5] = {};  // trace: per phase iterations, busy, longest, first start delay, end tail
    };
    /** Trace probes of the task loop iterations of one partitioned insert (5 phases). */
    struct Probes {
        std::atomic<std::uint64_t> cnt[5], busy[5], maxd[5], first[5], lastEnd[5];
        Probes() {
            for (int i = 0; i < 5; i++) {
                cnt[i] = busy[i] = maxd[i] = lastEnd[i] = 0;
                first[i] = ~std::uint64_t(0);
            }
        }
        void close(int i, std::uint64_t tb, std::uint64_t te, std::uint64_t* pq) {
            const std::uint64_t c = cnt[i].exchange(0);
            pq[i * 5 + 0] += c;
            pq[i * 5 + 1] += busy[i].exchange(0);
            pq[i * 5 + 2] += maxd[i].exchange(0);
            const std::uint64_t f = first[i].exchange(~std::uint64_t(0));
            const std::uint64_t l = lastEnd[i].exchange(0);
            if (c != 0) {
                pq[i * 5 + 3] += f > tb ? f - tb : 0;
                pq[i * 5 + 4] += te > l ? te - l : 0;
            }
        }
    };
    class Probe {
    public:
        Probe(Probes* p, int i) : ps(p), ph(i), t(p != nullptr ? now() : 0) {}
        ~Probe() {
            if (ps != nullptr) {
                const std::uint64_t e = now();
                ps->cnt[ph]++;
                ps->busy[ph] += e - t;
                amax(ps->maxd[ph], e - t);
                amin(ps->first[ph], t);
                amax(ps->lastEnd[ph], e);
            }
        }
        Probe(const Probe&) = delete;
        Probe& operator=(const Probe&) = delete;
        static void amax(std::atomic<std::uint64_t>& a, std::uint64_t v) {
            std::uint64_t c = a.load();
            while (c < v && !a.compare_exchange_weak(c, v)) {
            }
        }
        static void amin(std::atomic<std::uint64_t>& a, std::uint64_t v) {
            std::uint64_t c = a.load();
            while (c > v && !a.compare_exchange_weak(c, v)) {
            }
        }

    private:
        Probes* ps;
        int ph;
        std::uint64_t t;
    };
    /** Trace file of every group of 16+ operations (env SOUFFLE_BULK_TRACE=path, with SOUFFLE_BULK_OPS=1). */
    static const char* tracePath() {
        static const char* v = std::getenv("SOUFFLE_BULK_TRACE");
        return v;
    }
    std::vector<std::uint64_t> trace;
    struct Rec {
        char kind = 0;
        std::size_t idx = 0, nops = 0, arity = 0, indexes = 0;
        std::uint64_t ns = 0, calls = 0, tuples = 0, maxns = 0;
        std::uint64_t ph[PH] = {};
    };
    struct GRec {
        std::size_t nops = 0;
        std::uint64_t wall = 0, sum = 0, maxop = 0, calls = 0;
    };
    static std::uint64_t now() {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                                                  .count());
    }
    std::map<const void*, Rec> ops;
    std::map<const void*, GRec> groups;
    ~OpTimes() {
        if (!on()) {
            return;
        }
        if (tracePath() != nullptr) {
            if (FILE* f = std::fopen(tracePath(), "w")) {
                std::fwrite(trace.data(), sizeof(std::uint64_t), trace.size(), f);
                std::fclose(f);
            }
        }
        std::vector<std::pair<const void*, Rec>> v(ops.begin(), ops.end());
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
        std::uint64_t tot = 0;
        for (const auto& x : v) {
            tot += x.second.ns;
        }
        std::fprintf(stderr, "bulk-ops: total op time %.3f s over %zu targets\n", static_cast<double>(tot) * 1e-9,
                v.size());
        for (std::size_t i = 0; i < v.size() && i < 40; i++) {
            const Rec& r = v[i].second;
            std::fprintf(stderr,
                    "bulk-op: %c target=%p idx=%zu/%zu arity=%zu K=%zu time=%.3f calls=%llu tuples=%llu max=%.3f "
                    "ph(copy,split+bucket,master,sec-bucket,sec-insert,small)=%.3f,%.3f,%.3f,%.3f,%.3f,%.3f\n",
                    r.kind, v[i].first, r.idx, r.nops, r.arity, r.indexes, static_cast<double>(r.ns) * 1e-9,
                    static_cast<unsigned long long>(r.calls), static_cast<unsigned long long>(r.tuples),
                    static_cast<double>(r.maxns) * 1e-9, static_cast<double>(r.ph[0]) * 1e-9,
                    static_cast<double>(r.ph[1]) * 1e-9, static_cast<double>(r.ph[2]) * 1e-9,
                    static_cast<double>(r.ph[3]) * 1e-9, static_cast<double>(r.ph[4]) * 1e-9,
                    static_cast<double>(r.ph[5]) * 1e-9);
        }
        std::vector<std::pair<const void*, GRec>> g(groups.begin(), groups.end());
        std::sort(g.begin(), g.end(), [](const auto& a, const auto& b) { return a.second.wall > b.second.wall; });
        for (std::size_t i = 0; i < g.size() && i < 20; i++) {
            const GRec& r = g[i].second;
            std::fprintf(stderr, "bulk-group: first=%p nops=%zu calls=%llu wall=%.3f sumops=%.3f maxop=%.3f\n",
                    g[i].first, r.nops, static_cast<unsigned long long>(r.calls), static_cast<double>(r.wall) * 1e-9,
                    static_cast<double>(r.sum) * 1e-9, static_cast<double>(r.maxop) * 1e-9);
        }
    }
    static OpTimes& get() {
        static OpTimes t;
        return t;
    }
};

namespace detail {
template <class Tuple, class Cmp>
void sortRunTmp(std::vector<Tuple>& run, const Cmp& cmp, std::vector<Tuple>& tmp);
}  // namespace detail

/** One thread's tuples, on its own cache lines. */
template <class Tuple>
struct alignas(64) Lane {
    std::vector<Tuple> v;
    dup::RecentTable<Tuple> recent;  // insert buffers only (SOUFFLE_DUP_RECENT)
    // deferred head checks (SOUFFLE_HCK=2): candidates not yet checked against pendRel
    std::vector<Tuple> pend;
    const void* pendRel = nullptr;
    void (*pendDrain)(Lane&) = nullptr;
    void (*pendSort)(Lane&) = nullptr;                                    // split drain, step 1
    void (*pendCheck)(Lane&, std::size_t, std::size_t, std::vector<Tuple>&) = nullptr;  // step 2
    std::size_t pendIn = 0;          // candidates before the sort of the drain in progress
    std::vector<Tuple> pendTmp;  // radix sort scratch of the deferred blocks
    // SOUFFLE_HCK=4: measured deferred cost of this thread's queue
    std::uint64_t cands = 0;      // SOUFFLE_HCK=4: head-check candidates of this round
    std::uint64_t repeats = 0;    // SOUFFLE_HCK=4: of them, dropped as recent repeats at the push
    hck::LaneStats st;
};

template <class Tuple>
using Lanes = std::vector<Lane<Tuple>>;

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

/** Tuples of one input block, written in place by the parser (no zero fill). */
template <class Tuple>
using LoadChunk = std::vector<Tuple, NoInitAlloc<Tuple>>;

/**
 * The tuples of a bulk input load, one chunk per input block. Passed as `part` to
 * partitionedInsert(), the chunks are bucketed directly (no copy into the lanes); each chunk
 * is freed once bucketed.
 */
template <class Tuple>
struct ChunkList {
    mutable std::vector<LoadChunk<Tuple>> v;
    std::size_t size() const {
        std::size_t n = 0;
        for (const auto& c : v) {
            n += c.size();
        }
        return n;
    }
};

template <class Part>
struct IsChunkList : std::false_type {};
template <class Tuple>
struct IsChunkList<ChunkList<Tuple>> : std::true_type {};

/** Per-thread insert buffer of one relation. */
template <class Tuple>
class InsertBuffer {
public:
    InsertBuffer() : lanes(static_cast<std::size_t>(maxThreads())), recentBits(dup::recentBits()) {}

    void push(const Tuple& t) {
        const auto i = static_cast<std::size_t>(threadIndex());
        assert(i < lanes.size() && "more threads than insert buffer lanes");
        auto& lane = lanes[i];
        if (recentBits != 0 && lane.recent.seen(t, recentBits)) {
            return;
        }
        lane.v.push_back(t);
    }

    /**
     * Push t unless the relation rel (read-only until the next flush of this buffer) holds it:
     * the head check of a rule (NOT rel(t)), done per SOUFFLE_HCK (souffle/datastructure/HeadCheck.h):
     * 0 = rel.contains() now, 1 = finger search now, 2 = deferred: candidates are collected per
     * thread and checked in blocks, sorted in rel's master index order, with finger searches;
     * 3 = adaptive per site between 1 and a deferral to the flush. post() evaluates the rule's
     * conditions after the head check; it is called only for candidates that are not in rel
     * (modes 0, 1) or before a candidate is deferred (modes 2, 3).
     */
    template <class Rel, class Ctx, class Post>
    void pushHead(const Tuple& t, const Rel& rel, Ctx& ctx, hck::Site& site, Post&& post) {
        const auto i = static_cast<std::size_t>(threadIndex());
        assert(i < lanes.size() && "more threads than insert buffer lanes");
        auto& lane = lanes[i];
        std::uint64_t* steps = hck::statsOn() ? lane.st.steps : nullptr;
        switch (hck::mode()) {
            case 0:
                if (!rel.contains(t, ctx) && post()) {
                    push(t);
                }
                return;
            case 4:
                // the buffer's way for this round (closeRound), the same for every rule and thread
                lane.cands++;
                if (deferRound) {
                    if (post() && !(recentBits != 0 && lane.recent.seen(t, recentBits))) {
                        deferTo(lane, t, rel, hck::costBlock());
                    }
                    return;
                }
                [[fallthrough]];
            case 1:
                // one call site, always inlined (outlined, it cost netflix +1% instructions)
                checkNow(lane, t, rel, ctx, post, steps, site.lane(i));
                return;
            case 2:
                if (!post() || (recentBits != 0 && lane.recent.seen(t, recentBits))) {
                    return;
                }
                deferTo(lane, t, rel, hck::block());
                return;
            default: break;
        }
        // mode 3 (adaptive, see hck::SiteLane)
        hck::SiteLane* sl = site.lane(i);
        if (sl == nullptr || !sl->defer || (++sl->tick & 15) == 0) {
            // checked now: always while checking, every 16th candidate while deferring (sample)
            const bool in = rel.containsFinger(t, ctx, steps);
            if (sl != nullptr) {
                sl->record(in);
            }
            if (!in && post()) {
                push(t);
            }
            return;
        }
        if (!post() || (recentBits != 0 && lane.recent.seen(t, recentBits))) {
            return;
        }
        deferTo(lane, t, rel, hck::deferCap());
    }

    /**
     * Whether the candidate of site goes to the site's HeadBatch instead of pushHead: modes 1 and 4
     * (not in a deferred round), SOUFFLE_HCK_BATCH on, and the site's recent-push filter off for
     * this thread (SOUFFLE_HCK_RF_ADAPT). Counts the candidate as pushHead would.
     */
    bool batchable(hck::Site& site) {
        const int m = hck::mode();
        if (!hck::batchOn() || !(m == 1 || (m == 4 && !deferRound)) || !hck::recentFirst() ||
                !hck::recentAdapt() || recentBits == 0) {
            return false;
        }
        const auto i = static_cast<std::size_t>(threadIndex());
        hck::SiteLane* sl = site.lane(i);
        if (sl == nullptr || sl->rfOff == 0) {
            return false;
        }
        sl->rfOff--;
        if (m == 4) {
            lanes[i].cands++;
        }
        return true;
    }

    /** Push t, checked by a HeadBatch: rel does not hold it and its conditions hold (as checkNow
     * does with the recent-push filter off). */
    void pushChecked(const Tuple& t) {
        const auto i = static_cast<std::size_t>(threadIndex());
        assert(i < lanes.size() && "more threads than insert buffer lanes");
        lanes[i].v.push_back(t);
    }

    /** The head check at the push (modes 1 and 4). */
    template <class Rel, class Ctx, class Post>
    __attribute__((always_inline)) inline void checkNow(Lane<Tuple>& lane, const Tuple& t, const Rel& rel, Ctx& ctx, Post& post, std::uint64_t* steps, hck::SiteLane* sl) {
        if (hck::recentFirst() && recentBits != 0) {
            if (sl != nullptr && hck::recentAdapt()) {
                if (sl->rfOff != 0) {
                    // this site's repeats were rarely recent (SOUFFLE_HCK_RF_ADAPT): no filter
                    sl->rfOff--;
                    if (!rel.containsFinger(t, ctx, steps) && post()) {
                        lane.v.push_back(t);
                    }
                    return;
                }
            }
            // the recent table holds only tuples that are in rel or already buffered
            auto* rs = lane.recent.slotOf(t, recentBits);
            const bool hit = lane.recent.holds(rs, t);
            if (sl != nullptr && hck::recentAdapt()) {
                sl->recordRecent(hit);
            }
            if (hit) {
                lane.repeats++;
                return;
            }
            if (rel.containsFinger(t, ctx, steps)) {
                lane.recent.store(rs, t);
                return;
            }
            if (post()) {
                lane.recent.store(rs, t);
                lane.v.push_back(t);
            }
            return;
        }
        if (!rel.containsFinger(t, ctx, steps) && post()) {
            push(t);
        }
    }


    /** Queue t for a deferred check against rel; check the queue once it holds cap candidates. */
    template <class Rel>
    static void deferTo(Lane<Tuple>& lane, const Tuple& t, const Rel& rel, std::size_t cap) {
        if (lane.pendRel != static_cast<const void*>(&rel)) {
            if (!lane.pend.empty()) {
                lane.pendDrain(lane);
            }
            lane.pendRel = &rel;
            lane.pendDrain = &drainPending<Rel>;
            lane.pendSort = &sortPending<Rel>;
            lane.pendCheck = &checkPending<Rel>;
        }
        lane.pend.push_back(t);
        if (lane.pend.size() >= cap) {
            drainPending<Rel>(lane);
        }
    }

    /**
     * Check the deferred candidates of every lane (before a flush). In a parallel region
     * (tasked = true, called from a task) as a task loop, else in its own parallel region.
     */
    void drainAll(bool tasked) {
        std::size_t n = 0;
        for (const auto& l : lanes) {
            n += l.pend.size();
        }
        if (n == 0) {
            return;
        }
        const std::size_t L = lanes.size();
        if (n < 4096 || L < 2) {
            for (auto& l : lanes) {
                if (!l.pend.empty()) {
                    l.pendDrain(l);
                }
            }
            return;
        }
#ifdef _OPENMP
        // split drain: the lanes sort their queues in parallel, then the checks are spread over all
        // threads in chunks (one lane may hold most of the candidates: a thread that deferred while
        // the others checked at the push)
        auto sortLane = [&](std::size_t l) {
            if (!lanes[l].pend.empty()) {
                lanes[l].pendSort(lanes[l]);
            }
        };
        if (tasked) {
#pragma omp taskloop default(shared) num_tasks(boundedTasks(L))
            for (std::size_t l = 0; l < L; l++) {
                sortLane(l);
            }
        } else {
#pragma omp parallel for schedule(dynamic, 1) num_threads(std::min<int>(static_cast<int>(L), roundTeam()))
            for (std::size_t l = 0; l < L; l++) {
                sortLane(l);
            }
        }
        constexpr std::size_t C = 4096;
        struct Chunk {
            std::size_t lane, b, e;
            std::vector<Tuple> out;
        };
        std::vector<Chunk> chunks;
        for (std::size_t l = 0; l < L; l++) {
            const std::size_t m = lanes[l].pend.size();
            for (std::size_t b = 0; b < m; b += C) {
                chunks.push_back(Chunk{l, b, std::min(m, b + C), {}});
            }
        }
        const std::size_t K = chunks.size();
        auto checkChunk = [&](std::size_t c) {
            Chunk& ch = chunks[c];
            lanes[ch.lane].pendCheck(lanes[ch.lane], ch.b, ch.e, ch.out);
        };
        if (tasked) {
#pragma omp taskloop default(shared) num_tasks(boundedTasks(K))
            for (std::size_t c = 0; c < K; c++) {
                checkChunk(c);
            }
        } else {
#pragma omp parallel for schedule(dynamic, 1) num_threads(std::min<int>(static_cast<int>(L), roundTeam()))
            for (std::size_t c = 0; c < K; c++) {
                checkChunk(c);
            }
        }
        for (auto& ch : chunks) {
            auto& lane = lanes[ch.lane];
            lane.v.insert(lane.v.end(), ch.out.begin(), ch.out.end());
        }
        for (auto& l : lanes) {
            if (l.pendIn != 0) {
                finishDrain(l);
            }
        }
#else
        (void)tasked;
        for (auto& l : lanes) {
            if (!l.pend.empty()) {
                l.pendDrain(l);
            }
        }
#endif
    }

    ~InsertBuffer() {
        if (hck::statsOn()) {
            for (const auto& l : lanes) {
                hck::addStats(l.st);
            }
        }
    }

    /** Tuples held (lanes and deferred candidates), an estimate of the size of the next flush. */
    std::size_t sizeEstimate() const {
        std::size_t n = 0;
        for (const auto& l : lanes) {
            n += l.v.size() + l.pend.size();
        }
        return n;
    }

    /** The lanes, for a flush: the recent-push tables forget their tuples. */
    Lanes<Tuple>& getLanes() {
        if (hck::mode() == 4) {
            closeRound();
        }
        gen++;
        if (recentBits != 0) {
            for (auto& l : lanes) {
                l.recent.reset();
            }
        }
        return lanes;
    }

    /** Candidates buffered since the last flush, over all lanes (live stats, read between rules) */
    std::size_t size() const {
        std::size_t n = 0;
        for (const auto& l : lanes) {
            n += l.v.size() + l.pend.size();
        }
        return n;
    }

private:
    /** Sort the lane's candidates in rel's master order, drop repeats, keep those not in rel. */
    template <class Rel>
    static void drainPending(Lane<Tuple>& lane) {
        sortPending<Rel>(lane);
        checkPending<Rel>(lane, 0, lane.pend.size(), lane.v);
        finishDrain(lane);
    }

    /** Drain step 1: sort the lane's candidates in rel's master order and drop repeats. */
    template <class Rel>
    static void sortPending(Lane<Tuple>& lane) {
        auto& p = lane.pend;
        auto& rel = const_cast<Rel&>(*static_cast<const Rel*>(lane.pendRel));
        lane.pendIn = p.size();
        rel.bulkWithIndex(Rel::BulkMasterIndex, [&](auto& /* ind */, const auto& cmp) {
            detail::sortRunTmp(p, cmp, lane.pendTmp);
            p.erase(std::unique(p.begin(), p.end(), [&](const Tuple& a, const Tuple& b) { return cmp.equal(a, b); }),
                    p.end());
        });
    }

    /** Drain step 2: append the sorted candidates p[b, e) that rel does not hold to out. */
    template <class Rel>
    static void checkPending(Lane<Tuple>& lane, std::size_t b, std::size_t e, std::vector<Tuple>& out) {
        const auto& p = lane.pend;
        auto& rel = const_cast<Rel&>(*static_cast<const Rel*>(lane.pendRel));
        if constexpr (hybrid::HasSlOn<Rel>::value) {
            if (rel.slOn()) {
                // adaptive relation after its switch to set layout: its B-trees are empty
                for (std::size_t i = b; i < e; i++) {
                    if (!rel.contains(p[i])) {
                        out.push_back(p[i]);
                    }
                }
                return;
            }
        }
        rel.bulkWithIndex(Rel::BulkMasterIndex, [&](auto& ind, const auto& /* cmp */) {
            using Ind = std::remove_reference_t<decltype(ind)>;
            typename Ind::operation_hints hints;
            for (std::size_t i = b; i < e; i++) {
                if (!ind.containsFinger(p[i], hints, nullptr)) {
                    out.push_back(p[i]);
                }
            }
        });
    }

    /** Drain step 3: clear the queue and count the drain. */
    static void finishDrain(Lane<Tuple>& lane) {
        if (hck::statsOn()) {
            lane.st.drains++;
            lane.st.in += lane.pendIn;
            lane.st.uniq += lane.pend.size();
        }
        lane.pend.clear();
        lane.pendIn = 0;
    }

    /**
     * Mode 4: end of a round (at the flush). The cost of a round is its wall time from the previous
     * flush to this one (rules, head checks, deferred drains, flush) per head-check candidate; it
     * includes every cost of a way, so neither way is favoured by how it is timed. A round of at
     * least four blocks of candidates counts. The buffer checks at the push until it has the cost
     * of such a round in which candidates repeat (2% or more); then it defers one round on trial and keeps deferring while that measures
     * cheaper by the margin (SOUFFLE_HCK_COST_MARGIN). A losing trial is retried after 2, 4 .. 256
     * rounds; while deferring, a round checked at the push refreshes the other cost as often.
     */
    void closeRound() {
        const std::uint64_t now = hck::ticks();
        const std::uint64_t dt = now - lastTick;
        lastTick = now;
        std::uint64_t n = 0;
        std::uint64_t r = 0;
        for (auto& l : lanes) {
            n += l.cands;
            r += l.repeats;
            l.cands = l.repeats = 0;
        }
        if (n < 4 * hck::costBlock()) {
            return;
        }
        const double c = static_cast<double>(dt) / static_cast<double>(n);
        double& est = deferRound ? defCost : immCost;
        est = (est < 0 || trial || probe) ? c : 0.5 * (est + c);
        const double m = hck::costMargin();
        if (trial || probe) {
            trial = probe = false;
            const bool d = defCost < m * immCost;
            backoff = d ? 2 : std::min<std::uint32_t>(256, backoff * 2);
            deferRound = d;
            lastTry = gen;
        } else if (deferRound) {
            if (gen - lastTry > backoff) {
                probe = true;
                deferRound = false;
                hck::trialCount().fetch_add(1, std::memory_order_relaxed);
            }
        } else if ((defCost < 0 || gen - lastTry > backoff) && r * 50 >= n) {
            // a trial only where candidates repeat within the round (2% or more dropped as recent
            // repeats at the push): deferred blocks win by checking a repeated candidate once, and a
            // losing trial round costs up to twice a normal one
            trial = true;
            deferRound = true;
            hck::trialCount().fetch_add(1, std::memory_order_relaxed);
        }
        if (hck::statsOn()) {
            lanes[0].st.costRounds[deferRound ? 1 : 0]++;
        }
    }


    Lanes<Tuple> lanes;
    const unsigned recentBits;
    std::uint32_t gen = 1;  // flushes so far + 1: the round of mode 4 head checks
    // mode 4 (closeRound): this round's way and the measured costs of both ways (ticks per candidate)
    bool deferRound = false;
    bool trial = false;
    bool probe = false;
    double immCost = -1;
    double defCost = -1;
    std::uint32_t backoff = 2;
    std::uint32_t lastTry = 0;
    std::uint64_t lastTick = hck::ticks();
};

namespace detail {

/**
 * Position of the sample of the block [b, min(b + stride, size)): a pseudo-random one (splitmix64 of
 * the block start and a seed), not the first. Lanes are often sorted in another order than the
 * index the splitters are for (deferred head checks append their sorted queues, merges copy the
 * source in its own index order); the first tuple of every block then has the smallest values of
 * the columns that the lane's order puts after its leading ones, so splitters taken from block
 * starts cluster at the low end of every group of the lane's leading columns. On kafka-ci this made
 * ranges of up to 97M tuples next to ranges of 4M in a flush of 1.47G tuples (one range sorted for
 * 8 s while the other threads waited). A uniform position in every block is an unbiased stratified
 * sample. Deterministic: same input, same splitters (env SOUFFLE_BULK_SAMPLE_FIRST=1: block starts, as before).
 */
inline bool sampleFirstOfBlock() {
    static const bool v = [] {
        const char* e = std::getenv("SOUFFLE_BULK_SAMPLE_FIRST");
        return e != nullptr && std::string(e) == "1";
    }();
    return v;
}

inline std::size_t samplePos(std::size_t b, std::size_t stride, std::size_t size, std::uint64_t seed) {
    const std::size_t len = std::min(stride, size - b);
    if (len <= 1 || sampleFirstOfBlock()) {
        return b;
    }
    std::uint64_t z = (static_cast<std::uint64_t>(b) + seed * 0x9E3779B97F4A7C15ull) + 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    z ^= z >> 31;
    return b + static_cast<std::size_t>(z % len);
}

/**
 * Sample tuples per key range: 64, and 256 when the ranges average 1M tuples or more (the
 * spread of the range sizes shrinks with the square root of the sample; a sort of 256 x P
 * tuples is nothing next to ranges of 1M).
 */
inline std::size_t samplesPerRange(std::size_t n, std::size_t P) {
    return P != 0 && n / P >= (std::size_t(1) << 20) ? 256 : 64;
}

/** P-1 splitters in comparator order, sampled from the lanes. */
template <class Tuple, class Cmp>
void sampleSplitters(std::vector<Tuple>& split, const Lanes<Tuple>& src, std::size_t P, const Cmp& cmp) {
    std::size_t n = 0;
    for (const auto& lane : src) {
        n += lane.v.size();
    }
    std::vector<Tuple> sample;
    const std::size_t stride = std::max<std::size_t>(1, n / (samplesPerRange(n, P) * P));
    std::uint64_t seed = 0;
    for (const auto& lane : src) {
        const auto& v = lane.v;
        ++seed;
        for (std::size_t i = 0; i < v.size(); i += stride) {
            sample.push_back(v[samplePos(i, stride, v.size(), seed)]);
        }
    }
    std::sort(sample.begin(), sample.end(), [&](const Tuple& a, const Tuple& b) { return cmp.less(a, b); });
    split.clear();
    if (sample.empty()) {
        return;
    }
    for (std::size_t p = 1; p < P; p++) {
        split.push_back(sample[(sample.size() * p) / P]);
    }
}

/** P-1 splitters in comparator order, sampled from the chunks of a bulk input load. */
template <class Tuple, class Cmp>
void sampleSplitters(std::vector<Tuple>& split, const ChunkList<Tuple>& src, std::size_t P, const Cmp& cmp) {
    const std::size_t n = src.size();
    std::vector<Tuple> sample;
    const std::size_t stride = std::max<std::size_t>(1, n / (samplesPerRange(n, P) * P));
    std::uint64_t seed = 0;
    for (const auto& v : src.v) {
        ++seed;
        for (std::size_t i = 0; i < v.size(); i += stride) {
            sample.push_back(v[samplePos(i, stride, v.size(), seed)]);
        }
    }
    std::sort(sample.begin(), sample.end(), [&](const Tuple& a, const Tuple& b) { return cmp.less(a, b); });
    split.clear();
    if (sample.empty()) {
        return;
    }
    for (std::size_t p = 1; p < P; p++) {
        split.push_back(sample[(sample.size() * p) / P]);
    }
}

template <class Tuple, class Cmp>
std::size_t bucketOf(const std::vector<Tuple>& split, const Tuple& x, const Cmp& cmp) {
    return static_cast<std::size_t>(
            std::upper_bound(split.begin(), split.end(), x,
                    [&](const Tuple& a, const Tuple& b) { return cmp.less(a, b); }) -
            split.begin());
}

/**
 * Appends the tuples of src to the buckets mine (one per key range of split). A large src
 * (env SOUFFLE_BULK_EXACT_MB, default 16; 0: off) is counted per bucket first, so every bucket is
 * allocated once at its exact size instead of growing by doubling (up to 2x its tuples).
 */
template <class Tuple, class Src, class Cmp>
void bucketAll(std::vector<std::vector<Tuple>>& mine, const Src& src, const std::vector<Tuple>& split, const Cmp& cmp) {
    static const std::size_t exactBytes = [] {
        const char* e = std::getenv("SOUFFLE_BULK_EXACT_MB");
        const std::size_t mb = e ? static_cast<std::size_t>(std::strtoull(e, nullptr, 10)) : std::size_t(16);
        return mb == 0 ? ~std::size_t(0) : (mb << 20);
    }();
    if (src.size() * sizeof(Tuple) >= exactBytes) {
        std::vector<std::size_t> cnt(mine.size(), 0);
        for (const Tuple& x : src) {
            cnt[bucketOf(split, x, cmp)]++;
        }
        for (std::size_t b = 0; b < mine.size(); b++) {
            mine[b].reserve(mine[b].size() + cnt[b]);
        }
    }
    for (const Tuple& x : src) {
        mine[bucketOf(split, x, cmp)].push_back(x);
    }
}

/** Move the p-th bucket of every lane into out (the buckets are released). */
template <class Tuple>
void gather(std::vector<Tuple>& out, std::vector<std::vector<std::vector<Tuple>>>& buckets, std::size_t p) {
    std::size_t n = 0;
    for (const auto& b : buckets) {
        n += b[p].size();
    }
    out.clear();
    out.reserve(n);
    for (auto& b : buckets) {
        out.insert(out.end(), b[p].begin(), b[p].end());
        std::vector<Tuple>().swap(b[p]);
    }
}

/** Comparators with an order-preserving integer key: static sort_key(t), has_sort_key. */
template <class Cmp, class = void>
struct HasSortKey : std::false_type {};
template <class Cmp>
struct HasSortKey<Cmp, std::void_t<decltype(Cmp::has_sort_key), typename Cmp::sort_key_type>>
        : std::bool_constant<Cmp::has_sort_key> {};

/**
 * LSD radix sort of run by Cmp::sort_key, 8-bit digits; digits that are equal in all keys are
 * skipped. Stable, so it orders ties like any sort by the key; tmp is scratch space.
 */
template <class Tuple, class Cmp>
void radixSort(std::vector<Tuple>& run, std::vector<Tuple>& tmp) {
    using K = typename Cmp::sort_key_type;
    constexpr std::size_t D = sizeof(K);
    const std::size_t n = run.size();
    std::vector<std::uint32_t> hist(D * 256, 0);
    for (const Tuple& t : run) {
        K k = Cmp::sort_key(t);
        for (std::size_t d = 0; d < D; d++) {
            hist[d * 256 + static_cast<std::size_t>(k & 0xFF)]++;
            k >>= 8;
        }
    }
    tmp.resize(n);
    Tuple* src = run.data();
    Tuple* dst = tmp.data();
    for (std::size_t d = 0; d < D; d++) {
        std::uint32_t* h = &hist[d * 256];
        bool constant = false;
        for (std::size_t b = 0; b < 256; b++) {
            if (h[b] == n) {
                constant = true;
                break;
            }
            if (h[b] != 0) {
                break;
            }
        }
        if (constant) {
            continue;
        }
        std::uint32_t sum = 0;
        for (std::size_t b = 0; b < 256; b++) {
            const std::uint32_t c = h[b];
            h[b] = sum;
            sum += c;
        }
        const unsigned shift = static_cast<unsigned>(8 * d);
        for (std::size_t i = 0; i < n; i++) {
            const auto b = static_cast<std::size_t>((Cmp::sort_key(src[i]) >> shift) & 0xFF);
            dst[h[b]++] = src[i];
        }
        std::swap(src, dst);
    }
    if (src != run.data()) {
        run.swap(tmp);
    }
}

/** Build empty secondary indexes bottom-up too, not tuple by tuple (env SOUFFLE_BULK_SECONDARY=0: off). */
inline bool secondaryLoadOn() {
    static const bool on = [] {
        const char* e = std::getenv("SOUFFLE_BULK_SECONDARY");
        return e == nullptr || std::string(e) != "0";
    }();
    return on;
}

/** Grouped (tasked) flushes build empty secondary indexes bottom-up (env SOUFFLE_BULK_SECONDARY_TASKED=0: off). */
inline bool taskedSecondaryLoadOn() {
    static const bool on = [] {
        const char* e = std::getenv("SOUFFLE_BULK_SECONDARY_TASKED");
        return e == nullptr || std::string(e) != "0";
    }();
    return on;
}

/** Radix sort for keyed comparators (env SOUFFLE_BULK_RADIX=0: off). */
inline bool radixOn() {
    static const bool v = [] {
        const char* e = std::getenv("SOUFFLE_BULK_RADIX");
        return e == nullptr || std::string(e) != "0";
    }();
    return v;
}

template <class Tuple, class Cmp>
void sortRunTmp(std::vector<Tuple>& run, const Cmp& cmp, std::vector<Tuple>& tmp) {
    if constexpr (HasSortKey<Cmp>::value) {
        if (run.size() >= 256 && run.size() < (std::size_t(1) << 32) && radixOn()) {
            radixSort<Tuple, Cmp>(run, tmp);
            return;
        }
    }
    std::sort(run.begin(), run.end(), [&](const Tuple& a, const Tuple& b) { return cmp.less(a, b); });
}

template <class Tuple, class Cmp>
void sortRun(std::vector<Tuple>& run, const Cmp& cmp) {
    if constexpr (HasSortKey<Cmp>::value) {
        if (run.size() >= 256 && run.size() < (std::size_t(1) << 32) && radixOn()) {
            std::vector<Tuple> tmp;
            radixSort<Tuple, Cmp>(run, tmp);
            return;
        }
    }
    std::sort(run.begin(), run.end(), [&](const Tuple& a, const Tuple& b) { return cmp.less(a, b); });
}

/** True if the master index can be bulk loaded: bulk loading is on, the index is empty and a set. */
template <class Rel>
bool canBulkLoad(Rel& rel) {
    bool ok = false;
    if (bulkLoadOn()) {
        rel.bulkWithIndex(Rel::BulkMasterIndex, [&](auto& ind, const auto& /* cmp */) {
            using Ind = std::remove_reference_t<decltype(ind)>;
            if constexpr (Ind::bulk_loadable) {
                ok = ind.empty();
            }
        });
    }
    return ok;
}

/** Sort range p in master order and drop repeats (the bulk load path). */
template <class Rel, class Tuple>
void sortUniqueRun(Rel& rel, std::vector<Tuple>& run) {
    rel.bulkWithIndex(Rel::BulkMasterIndex, [&](auto& /* ind */, const auto& cmp) {
        sortRun(run, cmp);
        run.erase(std::unique(run.begin(), run.end(), [&](const Tuple& a, const Tuple& b) { return cmp.equal(a, b); }),
                run.end());
    });
}

/** True if index k can be bulk loaded: bulk loading is on, the index is empty and a set. */
template <class Rel>
bool canBulkLoadIndex(Rel& rel, std::size_t k) {
    bool ok = false;
    if (bulkLoadOn() && secondaryLoadOn()) {
        rel.bulkWithIndex(k, [&](auto& ind, const auto& /* cmp */) {
            using Ind = std::remove_reference_t<decltype(ind)>;
            if constexpr (Ind::bulk_loadable) {
                ok = ind.empty();
            }
        });
    }
    return ok;
}

/** Build the (empty) index k from the sorted, distinct, ordered ranges. */
template <class Rel, class Tuple>
void loadRuns(Rel& rel, const Lanes<Tuple>& runs, unsigned fillPercent, std::size_t k = Rel::BulkMasterIndex) {
    std::vector<std::size_t> start(runs.size() + 1, 0);
    for (std::size_t p = 0; p < runs.size(); p++) {
        start[p + 1] = start[p] + runs[p].v.size();
    }
    const std::size_t n = start.back();
    rel.bulkWithIndex(k, [&](auto& ind, const auto& /* cmp */) {
        using Ind = std::remove_reference_t<decltype(ind)>;
        if constexpr (Ind::bulk_loadable) {
            ind.bulkLoad(n, [&](std::size_t g) -> const Tuple& {
                const std::size_t p =
                        static_cast<std::size_t>(std::upper_bound(start.begin(), start.end(), g) - start.begin()) - 1;
                return runs[p].v[g - start[p]];
            }, fillPercent);
        }
    });
}

/** SOUFFLE_DUP_LANE: sort one insert buffer lane in master order and drop repeats. */
template <class Tuple, class Cmp>
void dedupLane(std::vector<Tuple>& v, const Cmp& cmp) {
    if (!dup::laneDedup() || v.size() < 2) {
        return;
    }
    const std::size_t in = v.size();
    sortRun(v, cmp);
    v.erase(std::unique(v.begin(), v.end(), [&](const Tuple& a, const Tuple& b) { return cmp.equal(a, b); }),
            v.end());
    if (dup::statsOn()) {
        dup::detail::stats().laneIn += in;
        dup::detail::stats().laneOut += v.size();
    }
}

/**
 * Phase clock of one partitioned insert (env SOUFFLE_BULK_PHASES=N: inserts of N or more tuples
 * print one line to stderr with the wall time of each phase and the summed busy time of its
 * threads, ms). Phases: 0 part copy, 1 master splitters, 2 bucket, 3 sort, 4 master build or
 * insert, 5 secondary splitters, 6 secondary bucket, 7 secondary sort/insert, 8 secondary build.
 */
class PhaseClock {
public:
    static constexpr int N = 9;
    static std::size_t threshold() {
        static const std::size_t v = [] {
            const char* e = std::getenv("SOUFFLE_BULK_PHASES");
            return e ? static_cast<std::size_t>(std::strtoull(e, nullptr, 10)) : std::size_t(0);
        }();
        return v;
    }
    PhaseClock() : on(threshold() != 0) {
        if (on) {
            last = now();
        }
    }
    void setTuples(std::size_t n) {
        tuples = n;
    }
    static std::uint64_t now() {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                                                  .count());
    }
    /** End of phase i (one thread, after the barrier of the phase). */
    void mark(int i) {
        const std::uint64_t t = now();
        wall[i] += t - last;
        last = t;
    }
    void addBusy(int i, std::uint64_t ns) {
        __atomic_fetch_add(&busy[i], ns, __ATOMIC_RELAXED);
    }
    void print(std::size_t threads, std::size_t indexes) const {
        if (!on || tuples < threshold()) {
            return;
        }
        std::string s;
        char b[64];
        for (int i = 0; i < N; i++) {
            std::snprintf(b, sizeof(b), " p%d=%.1f/%.1f", i, static_cast<double>(wall[i]) * 1e-6,
                    static_cast<double>(busy[i]) * 1e-6);
            s += b;
        }
        std::fprintf(stderr, "bulk-phases: tuples=%zu threads=%zu indexes=%zu%s\n", tuples, threads, indexes,
                s.c_str());
    }
    const bool on;

private:
    std::size_t tuples = 0;
    std::uint64_t last = 0;
    std::uint64_t wall[N] = {};
    std::uint64_t busy[N] = {};
};

/** Times the enclosing block into phase i of clock c (busy time) when c is on. */
class PhaseBusy {
public:
    PhaseBusy(PhaseClock& c, int i) : clock(c), phase(i), t0(c.on ? PhaseClock::now() : 0) {}
    ~PhaseBusy() {
        if (clock.on) {
            clock.addBusy(phase, PhaseClock::now() - t0);
        }
    }
    PhaseBusy(const PhaseBusy&) = delete;
    PhaseBusy& operator=(const PhaseBusy&) = delete;

private:
    PhaseClock& clock;
    int phase;
    std::uint64_t t0;
};

/**
 * Inserts into all indexes at once (env SOUFFLE_BULK_INDEP=0: off). When every index of a relation
 * is a set ordered by its keys' identity (each index holds every tuple once, in its own order),
 * inserting a tuple the relation already holds leaves every index unchanged. A partitioned insert
 * into a non-empty relation then buckets the tuples by every index at once and inserts all
 * (index, range) pairs in one task loop, instead of the master index first and the secondary
 * indexes after it, with only the tuples that were new: two phases and two barriers fewer, and the
 * secondary inserts run next to the master inserts. A tuple that was not new costs one lookup per
 * secondary index; the tuples of a merge of new facts are new.
 */
inline bool indepIndexesOn() {
    static const bool v = [] {
        const char* e = std::getenv("SOUFFLE_BULK_INDEP");
        return e == nullptr || std::string(e) != "0";
    }();
    return v;
}

/** True if every index of rel is a set ordered by key identity (Ind::bulk_loadable). */
template <class Rel>
bool allIndexesSets(Rel& rel) {
    bool ok = true;
    for (std::size_t k = 0; k < Rel::BulkIndexCount; k++) {
        rel.bulkWithIndex(k, [&](auto& ind, const auto& /* cmp */) {
            using Ind = std::remove_reference_t<decltype(ind)>;
            if constexpr (!Ind::bulk_loadable) {
                ok = false;
            }
            (void)ind;
        });
    }
    return ok;
}

template <class S, class = void>
struct HasSize : std::false_type {};
template <class S>
struct HasSize<S, std::void_t<decltype(std::declval<const S&>().size())>> : std::true_type {};

/** Tuples of a merge source: its size() if it has one, else counted over its partition. */
template <class Src, class Part>
std::size_t sourceSize(const Src& src, const Part& part) {
    if constexpr (HasSize<Src>::value) {
        return static_cast<std::size_t>(src.size());
    } else {
        std::size_t n = 0;
        for (const auto& chunk : part) {
            for (auto it = chunk.begin(); it != chunk.end(); ++it) {
                n++;
            }
        }
        return n;
    }
}

/** Batched leaf location in the range inserts (env SOUFFLE_BULK_BATCH_INSERT=0: off; see btree::insertBatch). */
inline bool batchInsertOn() {
    static const bool v = [] {
        const char* e = std::getenv("SOUFFLE_BULK_BATCH_INSERT");
        return e == nullptr || std::string(e) != "0";
    }();
    return v;
}

struct NoNew {
    void operator()(std::size_t) const {}
};

template <class Ind, class Tuple, class = void>
struct HasInsertBatch : std::false_type {};
template <class Ind, class Tuple>
struct HasInsertBatch<Ind, Tuple,
        std::void_t<decltype(std::declval<Ind&>().insertBatch(std::declval<const Tuple*>(), std::size_t(0),
                std::declval<typename Ind::operation_hints&>(), NoNew()))>> : std::true_type {};

/** Insert the sorted range run[0, n) into the index ind; onNew(i) for every run[i] that was new. */
template <class Ind, class Tuple, class F>
void insertRange(Ind& ind, const Tuple* run, std::size_t n, typename Ind::operation_hints& hints, F&& onNew) {
    if constexpr (HasInsertBatch<Ind, Tuple>::value) {
        if (batchInsertOn()) {
            ind.insertBatch(run, n, hints, onNew);
            return;
        }
    }
    for (std::size_t i = 0; i < n; i++) {
        if (ind.insert(run[i], hints)) {
            onNew(i);
        }
    }
}

/**
 * The partitioned insert as one key range on the calling thread: no tasks, no buckets. The tuples
 * (of part if not null, else of the lanes) are sorted in master order and inserted with one set of
 * hints; the new ones are then sorted and inserted into every secondary index. Lanes left empty.
 */
template <class Rel, class Tuple, class Part>
void serialInsert(Rel& rel, Lanes<Tuple>& lanes, const Part* part) {
    constexpr std::size_t K = Rel::BulkIndexCount;
    constexpr std::size_t M = Rel::BulkMasterIndex;
    std::vector<Tuple> run;
    if (part != nullptr) {
        for (const auto& chunk : *part) {
            for (const auto& x : chunk) {
                run.push_back(x);
            }
        }
    } else {
        std::size_t n = 0;
        for (const auto& l : lanes) {
            n += l.v.size();
        }
        run.reserve(n);
        for (auto& l : lanes) {
            run.insert(run.end(), l.v.begin(), l.v.end());
            releaseLane(l.v);
        }
    }
    rel.bulkWithIndex(M, [&](auto& ind, const auto& cmp) {
        using Ind = std::remove_reference_t<decltype(ind)>;
        sortRun(run, cmp);
        typename Ind::operation_hints hints;
        std::size_t w = 0;
        insertRange(ind, run.data(), run.size(), hints, [&](std::size_t i) { run[w++] = run[i]; });
        run.resize(w);
    });
    if constexpr (K > 1) {
        std::vector<Tuple> sec;
        for (std::size_t k = 0; k < K; k++) {
            if (k == M) {
                continue;
            }
            sec.assign(run.begin(), run.end());
            rel.bulkWithIndex(k, [&](auto& ind, const auto& cmp) {
                using Ind = std::remove_reference_t<decltype(ind)>;
                sortRun(sec, cmp);
                typename Ind::operation_hints hints;
                insertRange(ind, sec.data(), sec.size(), hints, NoNew());
            });
        }
    }
}

/**
 * The partitioned insert, in one parallel region of lanes.size() threads.
 * If part is not null, its chunks are first copied into the lanes (by all threads).
 * All lanes are left empty (capacity kept).
 */
template <class Rel, class Tuple, class Part>
void partitionedInsert(Rel& rel, Lanes<Tuple>& lanes, const Part* part, std::size_t nHint = 0) {
    constexpr std::size_t K = Rel::BulkIndexCount;
    constexpr std::size_t M = Rel::BulkMasterIndex;
    const std::size_t T = lanes.size();
    std::size_t n = nHint;
    if constexpr (IsChunkList<Part>::value) {
        n = part->size();
    } else if (part == nullptr) {
        n = 0;
        for (const auto& l : lanes) {
            n += l.v.size();
        }
    }
    const std::size_t P = rangeCount(std::min<std::size_t>(T, static_cast<std::size_t>(roundTeam())), n);
    if constexpr (!IsChunkList<Part>::value) {
        if (P == 1 && n != 0 && !canBulkLoad(rel)) {
            serialInsert(rel, lanes, part);
            return;
        }
    }

    std::vector<Tuple> masterSplit;
    // buckets[l][p]: tuples of lane l in key range p of the master index
    std::vector<std::vector<std::vector<Tuple>>> buckets(T, std::vector<std::vector<Tuple>>(P));
    // runs[p]: key range p of the master index, sorted; after the master insert only the new tuples
    Lanes<Tuple> runs(P);
    // secondary indexes: splitters and buckets [k][p][q]
    std::vector<std::vector<Tuple>> split(K);
    std::vector<std::vector<std::vector<std::vector<Tuple>>>> sbuckets(K);
    const bool load = canBulkLoad(rel);
    // secondary indexes that are empty and bulk loadable get the same bottom-up build
    std::vector<char> sload(K, 0);
    if (load) {
        for (std::size_t k = 0; k < K; k++) {
            sload[k] = k != M && canBulkLoadIndex(rel, k) ? 1 : 0;
        }
    }
    std::vector<Lanes<Tuple>> sruns(K);
    for (std::size_t k = 0; k < K; k++) {
        if (sload[k] != 0) {
            sruns[k] = Lanes<Tuple>(P);
        }
    }
    PhaseClock clock;
#define SOUFFLE_BULK_MARK(i)    \
    _Pragma("omp master") {     \
        if (clock.on) {         \
            clock.mark(i);      \
        }                       \
    }

    constexpr bool chunks = IsChunkList<Part>::value;
#pragma omp parallel num_threads(std::min<int>(static_cast<int>(T), roundTeam()))
    {
        if constexpr (chunks) {
            // bulk input load: the chunks are bucketed directly in phase 2
        } else if (part != nullptr) {
            auto& mine = lanes[static_cast<std::size_t>(threadIndex())].v;
#pragma omp for schedule(dynamic)
            for (std::size_t c = 0; c < part->size(); c++) {
                PhaseBusy pb(clock, 0);
                for (const auto& x : (*part)[c]) {
                    mine.push_back(x);
                }
            }
        }
        SOUFFLE_BULK_MARK(0)
#pragma omp single
        {
            PhaseBusy pb(clock, 1);
            if (clock.on) {
                std::size_t n = 0;
                for (const auto& l : lanes) {
                    n += l.v.size();
                }
                if constexpr (chunks) {
                    n += part->size();
                }
                clock.setTuples(n);
            }
            rel.bulkWithIndex(M, [&](auto& /* ind */, const auto& cmp) {
                if constexpr (chunks) {
                    sampleSplitters(masterSplit, *part, P, cmp);
                } else {
                    sampleSplitters(masterSplit, lanes, P, cmp);
                }
            });
            for (std::size_t k = 0; k < K; k++) {
                if (k != M) {
                    sbuckets[k].assign(P, std::vector<std::vector<Tuple>>(P));
                }
            }
        }
        SOUFFLE_BULK_MARK(1)
        // bucket each lane by master key range
        if constexpr (chunks) {
            // bulk input load: bucket each chunk into this thread's buckets, then free it
#pragma omp for schedule(dynamic, 1)
            for (std::size_t c = 0; c < part->v.size(); c++) {
                PhaseBusy pb(clock, 2);
                auto& src = part->v[c];
                auto& mine = buckets[static_cast<std::size_t>(threadIndex())];
                rel.bulkWithIndex(M, [&](auto& /* ind */, const auto& cmp) {
                    for (const Tuple& x : src) {
                        mine[bucketOf(masterSplit, x, cmp)].push_back(x);
                    }
                });
                LoadChunk<Tuple>().swap(src);
            }
        } else
#pragma omp for schedule(dynamic, 1)
        for (std::size_t l = 0; l < T; l++) {
            PhaseBusy pb(clock, 2);
            rel.bulkWithIndex(M, [&](auto& /* ind */, const auto& cmp) {
                if (part == nullptr) {
                    dedupLane(lanes[l].v, cmp);
                }
                auto& mine = buckets[l];
                bucketAll(mine, lanes[l].v, masterSplit, cmp);
            });
            releaseLane(lanes[l].v);
        }
        SOUFFLE_BULK_MARK(2)
        // master index: sort each range, insert, keep the tuples that were new
        if (load) {
            // empty master index: sort and deduplicate every range, then build the tree
#pragma omp for schedule(dynamic, 1)
            for (std::size_t p = 0; p < P; p++) {
                PhaseBusy pb(clock, 3);
                gather(runs[p].v, buckets, p);
                sortUniqueRun(rel, runs[p].v);
            }
            SOUFFLE_BULK_MARK(3)
#pragma omp single
            {
                PhaseBusy pb(clock, 4);
                loadRuns(rel, runs, part != nullptr && !chunks ? mergeLoadFill() : 100u);
            }
        } else
#pragma omp for schedule(dynamic, 1)
        for (std::size_t p = 0; p < P; p++) {
            PhaseBusy pb(clock, 4);
            auto& run = runs[p].v;
            gather(run, buckets, p);
            rel.bulkWithIndex(M, [&](auto& ind, const auto& cmp) {
                using Ind = std::remove_reference_t<decltype(ind)>;
                sortRun(run, cmp);
                typename Ind::operation_hints hints;
                std::size_t w = 0;
                insertRange(ind, run.data(), run.size(), hints, [&](std::size_t i) { run[w++] = run[i]; });
                run.resize(w);
            });
        }
        SOUFFLE_BULK_MARK(4)
        if constexpr (K > 1) {
            // splitters of every secondary index, sampled from the new tuples
#pragma omp for schedule(dynamic, 1)
            for (std::size_t k = 0; k < K; k++) {
                if (k != M) {
                    PhaseBusy pb(clock, 5);
                    rel.bulkWithIndex(k, [&](auto& /* ind */, const auto& cmp) {
                        sampleSplitters(split[k], runs, P, cmp);
                    });
                }
            }
            SOUFFLE_BULK_MARK(5)
            // bucket the new tuples of range p by every secondary index
#pragma omp for schedule(dynamic, 1)
            for (std::size_t p = 0; p < P; p++) {
                PhaseBusy pb(clock, 6);
                for (std::size_t k = 0; k < K; k++) {
                    if (k == M) {
                        continue;
                    }
                    rel.bulkWithIndex(k, [&](auto& /* ind */, const auto& cmp) {
                        auto& mine = sbuckets[k][p];
                        bucketAll(mine, runs[p].v, split[k], cmp);
                    });
                }
            }
            SOUFFLE_BULK_MARK(6)
            // sort and insert each (index, range) pair
#pragma omp for schedule(dynamic, 1)
            for (std::size_t kq = 0; kq < K * P; kq++) {
                PhaseBusy pb(clock, 7);
                const std::size_t k = kq / P;
                const std::size_t q = kq % P;
                if (k == M) {
                    continue;
                }
                if (sload[k] != 0) {
                    // empty secondary index: sort the range (distinct: the master dropped repeats)
                    auto& run = sruns[k][q].v;
                    gather(run, sbuckets[k], q);
                    rel.bulkWithIndex(k, [&](auto& /* ind */, const auto& cmp) { sortRun(run, cmp); });
                    continue;
                }
                std::vector<Tuple> run;
                gather(run, sbuckets[k], q);
                rel.bulkWithIndex(k, [&](auto& ind, const auto& cmp) {
                    using Ind = std::remove_reference_t<decltype(ind)>;
                    sortRun(run, cmp);
                    typename Ind::operation_hints hints;
                    insertRange(ind, run.data(), run.size(), hints, NoNew());
                });
            }
            SOUFFLE_BULK_MARK(7)
            // build the empty secondary indexes (leaves filled by tasks of this team)
#pragma omp single
            {
                PhaseBusy pb(clock, 8);
                for (std::size_t k = 0; k < K; k++) {
                    if (sload[k] != 0) {
                        loadRuns(rel, sruns[k], 100u, k);
                    }
                }
            }
            SOUFFLE_BULK_MARK(8)
        }
    }
#undef SOUFFLE_BULK_MARK
    clock.print(T, K);
}


}  // namespace detail

namespace detail {

/** The B-tree part of flush(): insert the (drained) lanes into rel and empty them. */
template <class Rel, class Tuple>
void flushLanes(Rel& rel, Lanes<Tuple>& lanes) {
    std::size_t n = 0;
    for (const auto& l : lanes) {
        n += l.v.size();
    }
    if (n == 0) {
        return;
    }
    dup::touch(rel);
    if (n < std::max<std::size_t>(minParallelTuples(), 2)) {
        auto ctx = rel.createContext();
        for (auto& l : lanes) {
            for (const Tuple& x : l.v) {
                rel.insert(x, ctx);
            }
            l.v.clear();
        }
        return;
    }
    partitionedInsert(rel, lanes, static_cast<const std::vector<std::vector<Tuple>>*>(nullptr));
}

/**
 * Burst set layout (Hybrid.h): a flush into a follower (@new/@delta of an adaptive relation) that is
 * big while the leader is in, or will switch to, set layout loads the lanes straight into a set
 * layout of the follower: no buckets, sorted runs or B-tree. Outside a parallel region only (the
 * set-layout fill runs its own parallel loops). Returns false if the flush is left to the caller
 * (nothing done); true if the buffer was flushed here (as set layout, or as B-tree if the drained
 * lanes turned out smaller than the estimate).
 */
template <class Rel, class Tuple>
bool burstFlush(Rel& rel, InsertBuffer<Tuple>& buf) {
    if constexpr (hybrid::IsFollower<Rel>::value) {
        if (!outsideParallel()) {
            return false;
        }
        if (!rel.slOn() && !rel.wantBurst(buf.sizeEstimate())) {
            return false;
        }
        Times::Scope timeScope(Times::Flush);
        buf.drainAll(false);
        auto& lanes = buf.getLanes();
        std::size_t n = 0;
        for (const auto& l : lanes) {
            n += l.v.size();
        }
        if (n == 0) {
            return true;
        }
        if (!rel.wantBurst(n)) {
            flushLanes(rel, lanes);
            return true;
        }
        dup::touch(rel);
        {
            hybrid::VecSource<Tuple> src;
            for (const auto& l : lanes) {
                src.add(l.v);
            }
            rel.burstFill(src);
        }
        for (auto& l : lanes) {
            releaseLane(l.v);
        }
        return true;
    } else {
        (void)rel;
        (void)buf;
        return false;
    }
}

}  // namespace detail

/**
 * Insert the buffered tuples into rel and empty the buffer. Small batches are inserted
 * by the calling thread. Must be called outside of a parallel region.
 */
template <class Rel, class Tuple>
void flush(Rel& rel, InsertBuffer<Tuple>& buf) {
    requireOutsideParallel("bulk::flush");
    if (detail::burstFlush(rel, buf)) {
        return;
    }
    Times::Scope timeScope(Times::Flush);
    buf.drainAll(false);
    auto& lanes = buf.getLanes();
    if constexpr (hybrid::HasSlOn<Rel>::value) {
        if (rel.slOn()) {
            // adaptive relation after its switch to set layout: single inserts
            for (auto& l : lanes) {
                for (const Tuple& x : l.v) {
                    rel.insert(x);
                }
                l.v.clear();
            }
            return;
        }
    }
    std::size_t n = 0;
    for (const auto& l : lanes) {
        n += l.v.size();
    }
    if (n == 0) {
        return;
    }
    dup::touch(rel);
    // one lane (a team of one thread) also takes the sorted insert: inserting tuple by tuple in
    // buffer order cost lucene 2typeH about 40 s of CPU at -j1 (onethread-work)
    if (n < std::max<std::size_t>(minParallelTuples(), 2)) {
        auto ctx = rel.createContext();
        for (auto& l : lanes) {
            for (const Tuple& x : l.v) {
                rel.insert(x, ctx);
            }
            l.v.clear();
        }
        return;
    }
    detail::partitionedInsert(rel, lanes, static_cast<const std::vector<std::vector<Tuple>>*>(nullptr));
}

/**
 * Insert all tuples of src into dst (same arity; src is not changed). Small sources are
 * inserted by the calling thread. Must be called outside of a parallel region.
 */
template <class Dst, class Src>
void merge(Dst& dst, const Src& src) {
    requireOutsideParallel("bulk::merge");
    if constexpr (hybrid::IsFollower<Src>::value) {
        // a follower that is not in set layout: read its B-tree directly (no hybrid::Iter per tuple)
        if (!src.slOn()) {
            using Ind = std::decay_t<decltype(src.btIndex())>;
            const hybrid::IndSource<Ind> view{src.btIndex()};
            merge(dst, view);
            return;
        }
    }
    if constexpr (hybrid::IsAdaptive<Dst, Src>::value) {
        // adaptive set layout: the relation may switch now; after the switch it merges itself
        if (dst.hybridMerge(src)) {
            return;
        }
    }
    Times::Scope timeScope(Times::Merge);
    using Tuple = typename Dst::t_tuple;
    const std::size_t minTuples = std::max<std::size_t>(minParallelTuples(), 2);
    const int T = std::min(maxThreads(), roundTeam());
    auto part = src.partition();
    std::size_t n = 0;
    for (const auto& chunk : part) {
        for (auto it = chunk.begin(); it != chunk.end() && n < minTuples; ++it) {
            n++;
        }
        if (n >= minTuples) {
            break;
        }
    }
    if (n == 0) {
        return;
    }
    dup::beginMerge(dst);
    // a team of one thread also takes the sorted (partitioned) insert, as in flush()
    if (n < minTuples) {
        auto ctx = dst.createContext();
        for (const auto& x : src) {
            dst.insert(x, ctx);
        }
    } else {
        Lanes<Tuple> lanes(static_cast<std::size_t>(std::max(T, 1)));
        detail::partitionedInsert(dst, lanes, &part, detail::sourceSize(src, part));
    }
    dup::endMerge(dst, src);
}


/**
 * SOUFFLE_BULK_CHUNK_LANES=0: a tasked merge copies the source chunks into the lane of the thread
 * that runs the copy task and buckets by lane (old). By default every source chunk gets its own lane
 * and the bucket loop runs over the chunks, into the buckets of the running thread: in a bulk group
 * only the threads free at the time took copy tasks (kafka-ci, 64 threads: ~15 lanes per call), so
 * the bucket loop of a big merge had ~15 uneven items (VarPointsTo: bucket phase util 6 of 64).
 */
inline bool chunkLanesOn() {
    static const bool v = [] {
        const char* e = std::getenv("SOUFFLE_BULK_CHUNK_LANES");
        return e == nullptr || std::string(e) != "0";
    }();
    return v;
}

namespace detail {

/**
 * The partitioned insert as OpenMP tasks: the same phases as partitionedInsert(), each a task
 * loop, called from a task inside a parallel region of lanes.size() threads. While a phase of
 * one operation waits for its last range, the other threads run tasks of other operations.
 */
template <class Rel, class Tuple, class Part>
void partitionedInsertTasked(
        Rel& rel, Lanes<Tuple>& lanes, const Part* part, std::uint64_t* ph = nullptr, std::size_t nHint = 0,
        std::uint64_t* pq = nullptr) {
#ifdef _OPENMP
    std::uint64_t phLast = ph != nullptr ? OpTimes::now() : 0;
    OpTimes::Probes probesStore;
    OpTimes::Probes* probes = pq != nullptr ? &probesStore : nullptr;
    auto mark = [&](int i) {
        if (ph != nullptr) {
            const std::uint64_t t = OpTimes::now();
            if (probes != nullptr) {
                probes->close(i, phLast, t, pq);
            }
            ph[i] += t - phLast;
            phLast = t;
        }
    };
    constexpr std::size_t K = Rel::BulkIndexCount;
    constexpr std::size_t M = Rel::BulkMasterIndex;
    const std::size_t T = lanes.size();
    std::size_t n = nHint;
    if (part == nullptr) {
        n = 0;
        for (const auto& l : lanes) {
            n += l.v.size();
        }
    }
    const std::size_t P = rangeCount(std::min<std::size_t>(T, static_cast<std::size_t>(roundTeam())), n);
    if (P == 1 && n != 0 && !canBulkLoad(rel)) {
        serialInsert(rel, lanes, part);
        mark(2);
        return;
    }

    std::vector<Tuple> masterSplit;
    std::vector<std::vector<std::vector<Tuple>>> buckets(T, std::vector<std::vector<Tuple>>(P));
    Lanes<Tuple> runs(P);
    std::vector<std::vector<Tuple>> split(K);
    std::vector<std::vector<std::vector<std::vector<Tuple>>>> sbuckets(K);
    const bool load = canBulkLoad(rel);
    // secondary indexes that are empty and bulk loadable get the same bottom-up build
    std::vector<char> sload(K, 0);
    if (load) {
        for (std::size_t k = 0; k < K; k++) {
            sload[k] = k != M && canBulkLoadIndex(rel, k) ? 1 : 0;
        }
    }
    std::vector<Lanes<Tuple>> sruns(K);
    for (std::size_t k = 0; k < K; k++) {
        if (sload[k] != 0) {
            sruns[k] = Lanes<Tuple>(P);
        }
    }

    // chunk lanes (see chunkLanesOn): one lane per source chunk, bucketed by chunk into the
    // buckets of the thread that runs the task
    const bool byChunk = part != nullptr && chunkLanesOn();
    Lanes<Tuple> clanes(byChunk ? part->size() : 0);
    Lanes<Tuple>& srcLanes = byChunk ? clanes : lanes;
    if (byChunk) {
#pragma omp taskloop default(shared) num_tasks(boundedTasks(part->size()))
        for (std::size_t c = 0; c < part->size(); c++) {
            OpTimes::Probe probe_(probes, 0);
            auto& mine = clanes[c].v;
            for (const auto& x : (*part)[c]) {
                mine.push_back(x);
            }
        }
    } else if (part != nullptr) {
        // copy the chunks into the lane of the thread that runs the task
#pragma omp taskloop default(shared) num_tasks(boundedTasks(part->size()))
        for (std::size_t c = 0; c < part->size(); c++) {
            OpTimes::Probe probe_(probes, 0);
            auto& mine = lanes[static_cast<std::size_t>(threadIndex())].v;
            for (const auto& x : (*part)[c]) {
                mine.push_back(x);
            }
        }
    }
    const std::size_t L = srcLanes.size();
    auto bucketLane = [&](std::size_t l) { return byChunk ? static_cast<std::size_t>(threadIndex()) : l; };
    mark(0);
    if constexpr (K > 1) {
        if (!load && indepIndexesOn() && allIndexesSets(rel)) {
            // every index independently: splitters, buckets [k][lane][range], then all (k, range) inserts
            for (std::size_t k = 0; k < K; k++) {
                rel.bulkWithIndex(k, [&](auto& /* ind */, const auto& cmp) { sampleSplitters(split[k], srcLanes, P, cmp); });
                sbuckets[k].assign(T, std::vector<std::vector<Tuple>>(P));
            }
#pragma omp taskloop default(shared) num_tasks(boundedTasks(L))
            for (std::size_t l = 0; l < L; l++) {
                OpTimes::Probe probe_(probes, 1);
                if (part == nullptr) {
                    rel.bulkWithIndex(M, [&](auto& /* ind */, const auto& cmp) { dedupLane(lanes[l].v, cmp); });
                }
                const std::size_t bl = bucketLane(l);
                for (std::size_t k = 0; k < K; k++) {
                    rel.bulkWithIndex(k, [&](auto& /* ind */, const auto& cmp) {
                        auto& mine = sbuckets[k][bl];
                        bucketAll(mine, srcLanes[l].v, split[k], cmp);
                    });
                }
                releaseLane(srcLanes[l].v);
            }
            mark(1);
#pragma omp taskloop default(shared) num_tasks(boundedTasks(K * P))
            for (std::size_t kq = 0; kq < K * P; kq++) {
                OpTimes::Probe probe_(probes, 2);
                const std::size_t k = kq / P;
                const std::size_t q = kq % P;
                std::vector<Tuple> run;
                gather(run, sbuckets[k], q);
                rel.bulkWithIndex(k, [&](auto& ind, const auto& cmp) {
                    using Ind = std::remove_reference_t<decltype(ind)>;
                    sortRun(run, cmp);
                    typename Ind::operation_hints hints;
                    insertRange(ind, run.data(), run.size(), hints, NoNew());
                });
            }
            mark(2);
            return;
        }
    }
    rel.bulkWithIndex(M, [&](auto& /* ind */, const auto& cmp) { sampleSplitters(masterSplit, srcLanes, P, cmp); });
    for (std::size_t k = 0; k < K; k++) {
        if (k != M) {
            sbuckets[k].assign(P, std::vector<std::vector<Tuple>>(P));
        }
    }
#pragma omp taskloop default(shared) num_tasks(boundedTasks(L))
    for (std::size_t l = 0; l < L; l++) {
        OpTimes::Probe probe_(probes, 1);
        rel.bulkWithIndex(M, [&](auto& /* ind */, const auto& cmp) {
            if (part == nullptr) {
                dedupLane(lanes[l].v, cmp);
            }
            auto& mine = buckets[bucketLane(l)];
            bucketAll(mine, srcLanes[l].v, masterSplit, cmp);
        });
        releaseLane(srcLanes[l].v);
    }
    mark(1);
    if (load) {
#pragma omp taskloop default(shared) num_tasks(boundedTasks(P))
        for (std::size_t p = 0; p < P; p++) {
            OpTimes::Probe probe_(probes, 2);
            gather(runs[p].v, buckets, p);
            sortUniqueRun(rel, runs[p].v);
        }
        loadRuns(rel, runs, part != nullptr ? mergeLoadFill() : 100u);
    } else
#pragma omp taskloop default(shared) num_tasks(boundedTasks(P))
    for (std::size_t p = 0; p < P; p++) {
        OpTimes::Probe probe_(probes, 2);
        auto& run = runs[p].v;
        gather(run, buckets, p);
        rel.bulkWithIndex(M, [&](auto& ind, const auto& cmp) {
            using Ind = std::remove_reference_t<decltype(ind)>;
            sortRun(run, cmp);
            typename Ind::operation_hints hints;
            std::size_t w = 0;
            insertRange(ind, run.data(), run.size(), hints, [&](std::size_t i) { run[w++] = run[i]; });
            run.resize(w);
        });
    }
    mark(2);
    if constexpr (K > 1) {
        for (std::size_t k = 0; k < K; k++) {
            if (k != M) {
                rel.bulkWithIndex(k, [&](auto& /* ind */, const auto& cmp) { sampleSplitters(split[k], runs, P, cmp); });
            }
        }
#pragma omp taskloop default(shared) num_tasks(boundedTasks(P))
        for (std::size_t p = 0; p < P; p++) {
            OpTimes::Probe probe_(probes, 3);
            for (std::size_t k = 0; k < K; k++) {
                if (k == M) {
                    continue;
                }
                rel.bulkWithIndex(k, [&](auto& /* ind */, const auto& cmp) {
                    auto& mine = sbuckets[k][p];
                    bucketAll(mine, runs[p].v, split[k], cmp);
                });
            }
        }
        mark(3);
#pragma omp taskloop default(shared) num_tasks(boundedTasks(K * P))
        for (std::size_t kq = 0; kq < K * P; kq++) {
            OpTimes::Probe probe_(probes, 4);
            const std::size_t k = kq / P;
            const std::size_t q = kq % P;
            if (k == M) {
                continue;
            }
            if (sload[k] != 0 && taskedSecondaryLoadOn()) {
                // empty secondary index: sort the range (distinct: the master dropped repeats)
                auto& run = sruns[k][q].v;
                gather(run, sbuckets[k], q);
                rel.bulkWithIndex(k, [&](auto& /* ind */, const auto& cmp) { sortRun(run, cmp); });
                continue;
            }
            std::vector<Tuple> run;
            gather(run, sbuckets[k], q);
            rel.bulkWithIndex(k, [&](auto& ind, const auto& cmp) {
                using Ind = std::remove_reference_t<decltype(ind)>;
                sortRun(run, cmp);
                typename Ind::operation_hints hints;
                insertRange(ind, run.data(), run.size(), hints, NoNew());
            });
        }
        // build the empty secondary indexes bottom-up, as the untasked insert does (leaves filled
        // by tasks), instead of P concurrent range inserts into an empty tree
        for (std::size_t k = 0; k < K; k++) {
            if (sload[k] != 0 && taskedSecondaryLoadOn()) {
                loadRuns(rel, sruns[k], 100u, k);
            }
        }
        mark(4);
    }
#else
    (void)ph;
    partitionedInsert(rel, lanes, part, nHint);
#endif
}

}  // namespace detail

template <class Rel>
void purgeKeepNodes(Rel& rel);

/**
 * Independent flushes and merges, run at the same time. The synthesiser groups operations
 * that write different relations and read no relation another one writes. run() starts one
 * parallel region with one task per operation; the phases of each operation are task loops,
 * so a thread that is done with one operation's phase works on another operation instead of
 * waiting at a barrier. With SOUFFLE_BULK_GROUP=0, or one thread, they run one after another.
 */
class Group {
public:
    /** Group::Merges: a group of merges only, run one after another with SOUFFLE_MERGE_GROUP=0. */
    enum MergesTag { Merges };
    Group() = default;
    explicit Group(MergesTag) : mergesOnly(true) {}

    template <class Rel, class Tuple>
    void flush(Rel& rel, InsertBuffer<Tuple>& buf) {
        // burst set layout: done now, outside the group (the group's operations are independent)
        if (detail::burstFlush(rel, buf)) {
            return;
        }
        hasFlush = true;
        info.push_back(Info{'F', &buf, sizeof(Tuple) / sizeof(RamDomain), Rel::BulkIndexCount});
        sizes.push_back([&buf]() { return buf.sizeEstimate(); });
        ops.push_back([&rel, &buf](bool tasked, OpTimes::Stat* st) {
            if constexpr (hybrid::HasSlOn<Rel>::value) {
                if (tasked && rel.slOn()) {
                    // adaptive relation after its switch to set layout (single inserts)
                    buf.drainAll(true);
                    for (auto& l : buf.getLanes()) {
                        for (const Tuple& x : l.v) {
                            rel.insert(x);
                        }
                        l.v.clear();
                    }
                    return;
                }
            }
            if (!tasked) {
                bulk::flush(rel, buf);
                return;
            }
            buf.drainAll(true);
            auto& lanes = buf.getLanes();
            std::size_t n = 0;
            for (const auto& l : lanes) {
                n += l.v.size();
            }
            if (n == 0) {
                return;
            }
            dup::touch(rel);
            if (st != nullptr) {
                st->tuples = n;
            }
            if (n < std::max<std::size_t>(minParallelTuples(), 2) || lanes.size() < 2) {
                auto ctx = rel.createContext();
                for (auto& l : lanes) {
                    for (const Tuple& x : l.v) {
                        rel.insert(x, ctx);
                    }
                    l.v.clear();
                }
                return;
            }
            detail::partitionedInsertTasked(rel, lanes, static_cast<const std::vector<std::vector<Tuple>>*>(nullptr),
                    st != nullptr ? st->ph : nullptr, n,
                    st != nullptr && OpTimes::tracePath() != nullptr ? st->pq : nullptr);
        });
    }

    template <class Dst, class Src>
    void merge(Dst& dst, const Src& src) {
        if constexpr (hybrid::IsFollower<Src>::value) {
            // a follower that is not in set layout: merge from its B-tree (plain iterators); the
            // view lives as long as the group
            if (!src.slOn()) {
                using Ind = std::decay_t<decltype(src.btIndex())>;
                auto view = std::make_shared<hybrid::IndSource<Ind>>(hybrid::IndSource<Ind>{src.btIndex()});
                views.push_back(view);
                merge(dst, *view);
                return;
            }
        }
        if constexpr (hybrid::IsAdaptive<Dst, Src>::value) {
            // adaptive set layout: decided (and, after the switch, merged) now, outside the group
            if (dst.hybridMerge(src)) {
                return;
            }
        }
        info.push_back(Info{'M', &dst, sizeof(typename Dst::t_tuple) / sizeof(RamDomain), Dst::BulkIndexCount});
        if constexpr (detail::HasSize<Src>::value) {
            sizes.push_back([&src]() { return static_cast<std::size_t>(src.size()); });
        } else {
            sizes.push_back(nullptr);
        }
        ops.push_back([&dst, &src](bool tasked, OpTimes::Stat* st) {
            if (!tasked) {
                bulk::merge(dst, src);
                return;
            }
            using Tuple = typename Dst::t_tuple;
            const std::size_t minTuples = std::max<std::size_t>(minParallelTuples(), 2);
            auto part = src.partition();
            std::size_t n = 0;
            for (const auto& chunk : part) {
                for (auto it = chunk.begin(); it != chunk.end() && n < minTuples; ++it) {
                    n++;
                }
                if (n >= minTuples) {
                    break;
                }
            }
            if (n == 0) {
                return;
            }
            dup::beginMerge(dst);
            if (st != nullptr) {
                st->tuples = detail::sourceSize(src, part);
            }
            if (n < minTuples) {
                auto ctx = dst.createContext();
                for (const auto& x : src) {
                    dst.insert(x, ctx);
                }
            } else {
                Lanes<Tuple> lanes(static_cast<std::size_t>(teamThreads()));
                detail::partitionedInsertTasked(dst, lanes, &part, st != nullptr ? st->ph : nullptr, detail::sourceSize(src, part),
                        st != nullptr && OpTimes::tracePath() != nullptr ? st->pq : nullptr);
            }
            dup::endMerge(dst, src);
        });
    }

    /**
     * A clear that keeps the nodes for the next bulk load (purgeKeepNodes), as one more task:
     * the synthesiser moves the clear of a @new relation after its swap here, as a clear of the
     * @delta relation before the swap, so it runs while the merges run instead of in a
     * ClearGroup region of its own.
     */
    template <class Rel>
    void clearKeepNodes(Rel& rel) {
        info.push_back(Info{'C', &rel, 0, 1});
        if constexpr (detail::HasSize<Rel>::value) {
            sizes.push_back([&rel]() { return static_cast<std::size_t>(rel.size()); });
        } else {
            sizes.push_back(nullptr);
        }
        ops.push_back([&rel](bool /* tasked */, OpTimes::Stat* /* st */) { purgeKeepNodes(rel); });
    }

    /** Run all operations; must be called outside of a parallel region. */
    void run() {
        Times::Scope timeScope(hasFlush ? Times::Flush : Times::Merge);
        const int T = std::min(maxThreads(), roundTeam());
        const bool timed = OpTimes::on();
        std::vector<OpTimes::Stat> stats(timed ? ops.size() : 0);
        const std::uint64_t g0 = timed ? OpTimes::now() : 0;
        if (ops.size() < 2 || T < 2 || !enabled() || (mergesOnly && !mergesEnabled())) {
            for (std::size_t i = 0; i < ops.size(); i++) {
                if (timed) {
                    stats[i].t0 = OpTimes::now();
                }
                ops[i](false, nullptr);
                if (timed) {
                    stats[i].t1 = OpTimes::now();
                }
            }
        } else {
#ifdef _OPENMP
            // largest first: the operations in order of tuples times indexes, so the longest ones
            // start (and queue the tasks of their phases) before the small ones; merges of an
            // empty source get no task (they would return at once)
            std::vector<std::size_t> order(ops.size());
            for (std::size_t i = 0; i < ops.size(); i++) {
                order[i] = i;
            }
            if (orderOn()) {
                std::vector<std::size_t> cost(ops.size(), 0);
                std::size_t m = 0;
                for (std::size_t i = 0; i < ops.size(); i++) {
                    const bool known = static_cast<bool>(sizes[i]);
                    const std::size_t n = known ? sizes[i]() : 1;
                    if (known && n == 0 && info[i].kind == 'M') {
                        continue;
                    }
                    cost[i] = n * std::max<std::size_t>(1, info[i].indexes);
                    order[m++] = i;
                }
                order.resize(m);
                std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return cost[a] > cost[b]; });
            }
#pragma omp parallel num_threads(T)
#pragma omp single
            {
                for (std::size_t i : order) {
#pragma omp task default(shared) firstprivate(i)
                    {
                        OpTimes::Stat* st = timed ? &stats[i] : nullptr;
                        if (st != nullptr) {
                            st->t0 = OpTimes::now();
                            st->thr = threadIndex();
                        }
                        ops[i](true, st);
                        if (st != nullptr) {
                            st->t1 = OpTimes::now();
                        }
                    }
                }
            }
#endif
        }
        if (timed && !ops.empty()) {
            auto& ot = OpTimes::get();
            auto& g = ot.groups[info[0].target];
            g.nops = ops.size();
            g.calls++;
            g.wall += OpTimes::now() - g0;
            std::uint64_t mx = 0;
            for (std::size_t i = 0; i < ops.size(); i++) {
                const auto& st = stats[i];
                const std::uint64_t d = st.t1 - st.t0;
                g.sum += d;
                mx = std::max(mx, d);
                auto& r = ot.ops[info[i].target];
                r.kind = info[i].kind;
                r.idx = i;
                r.nops = ops.size();
                r.arity = info[i].arity;
                r.indexes = info[i].indexes;
                r.ns += d;
                r.calls++;
                r.tuples += st.tuples;
                r.maxns = std::max(r.maxns, d);
                std::uint64_t phs = 0;
                for (int k = 0; k < OpTimes::PH - 1; k++) {
                    r.ph[k] += st.ph[k];
                    phs += st.ph[k];
                }
                r.ph[OpTimes::PH - 1] += d > phs ? d - phs : 0;
            }
            g.maxop += mx;
            if (OpTimes::tracePath() != nullptr && ops.size() >= 16) {
                auto& tr = ot.trace;
                tr.push_back(0xFFFFFFFFFFFFFFFFull);
                tr.push_back(reinterpret_cast<std::uintptr_t>(info[0].target));
                tr.push_back(ops.size());
                tr.push_back(static_cast<std::uint64_t>(T));
                tr.push_back(g0);
                tr.push_back(OpTimes::now());
                for (std::size_t i = 0; i < ops.size(); i++) {
                    const auto& st = stats[i];
                    tr.push_back(st.t0);
                    tr.push_back(st.t1);
                    tr.push_back(st.tuples);
                    tr.push_back(static_cast<std::uint64_t>(static_cast<std::int64_t>(st.thr)));
                    for (int k = 0; k < OpTimes::PH - 1; k++) {
                        tr.push_back(st.ph[k]);
                    }
                    for (int k = 0; k < 25; k++) {
                        tr.push_back(st.pq[k]);
                    }
                }
            }
        }
    }

    static bool enabled() {
        static const bool on = [] {
            const char* e = std::getenv("SOUFFLE_BULK_GROUP");
            return e == nullptr || std::string(e) != "0";
        }();
        return on;
    }

    /** Largest operations first (env SOUFFLE_BULK_ORDER=0: in program order, every one a task). */
    static bool orderOn() {
        static const bool on = [] {
            const char* e = std::getenv("SOUFFLE_BULK_ORDER");
            return e == nullptr || std::string(e) != "0";
        }();
        return on;
    }

    static bool mergesEnabled() {
        static const bool on = [] {
            const char* e = std::getenv("SOUFFLE_MERGE_GROUP");
            return e == nullptr || std::string(e) != "0";
        }();
        return on;
    }

private:
    struct Info {
        char kind;
        const void* target;
        std::size_t arity, indexes;
    };
    std::vector<std::function<void(bool, OpTimes::Stat*)>> ops;
    std::vector<std::shared_ptr<void>> views;  // merge sources made by merge() (follower B-tree views)
    std::vector<Info> info;
    std::vector<std::function<std::size_t()>> sizes;  // tuples of each operation (null: unknown)
    bool mergesOnly = false;
    bool hasFlush = false;
};

template <class Rel, class = void>
struct HasPurgeKeepNodes : std::false_type {};
template <class Rel>
struct HasPurgeKeepNodes<Rel, std::void_t<decltype(std::declval<Rel&>().purgeKeepNodes())>> : std::true_type {};

/**
 * Empties a relation that the next round fills again (the new relation of a fixpoint loop): B-tree
 * relations keep their nodes for the bulk load of the next flush (btree::clearKeepNodes); other
 * relations are purged.
 */
template <class Rel>
void purgeKeepNodes(Rel& rel) {
    if constexpr (HasPurgeKeepNodes<Rel>::value) {
        rel.purgeKeepNodes();
    } else {
        rel.purge();
    }
}

/**
 * SOUFFLE_CLEAR_TIMES=1 (run time, diagnosis): wall time of every clear of a ClearGroup, summed per
 * (group size, position) and printed at exit with the region wall times.
 */
struct ClearTimes {
    struct Slot {
        std::atomic<std::uint64_t> ns{0}, maxns{0}, calls{0};
    };
    static bool on() {
        static const bool v = [] {
            const char* e = std::getenv("SOUFFLE_CLEAR_TIMES");
            return e != nullptr && std::string(e) != "0";
        }();
        return v;
    }
    static ClearTimes& get() {
        static ClearTimes t;
        return t;
    }
    Slot& slot(std::size_t n, std::size_t i) {
        std::lock_guard<std::mutex> lock(m);
        return slots[{n, i}];
    }
    std::mutex m;
    std::map<std::pair<std::size_t, std::size_t>, Slot> slots;
    std::atomic<std::uint64_t> wall{0}, runs{0};
    ~ClearTimes() {
        if (!on()) {
            return;
        }
        std::vector<std::pair<std::uint64_t, std::string>> rows;
        std::uint64_t sum = 0;
        for (auto& [k, v] : slots) {
            sum += v.ns.load();
            char b[160];
            std::snprintf(b, sizeof b, "  group %zu op %zu: %.3f s, max %.3f ms, calls %llu", k.first, k.second,
                    static_cast<double>(v.ns.load()) * 1e-9, static_cast<double>(v.maxns.load()) * 1e-6,
                    static_cast<unsigned long long>(v.calls.load()));
            rows.push_back({v.ns.load(), b});
        }
        std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        std::fprintf(stderr, "clear times: %llu group runs, wall %.3f s, sum of clears %.3f s\n",
                static_cast<unsigned long long>(runs.load()), static_cast<double>(wall.load()) * 1e-9,
                static_cast<double>(sum) * 1e-9);
        for (std::size_t i = 0; i < rows.size() && i < 20; i++) {
            std::fprintf(stderr, "%s\n", rows[i].second.c_str());
        }
    }
};

/**
 * Independent clears (relation purges) run as concurrent tasks: the nodes of several relations
 * are freed at the same time. The synthesiser only groups clears of different relations that no
 * later statement of their run touches. SOUFFLE_CLEAR_GROUP=0: one after another.
 */
class ClearGroup {
public:
    template <class F>
    void add(F&& f) {
        if (ClearTimes::on()) {
            const std::size_t i = ops.size();
            ops.emplace_back([this, i, g = std::function<void()>(std::forward<F>(f))]() {
                const auto t0 = std::chrono::steady_clock::now();
                g();
                const auto ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - t0)
                                                                   .count());
                pending.push_back({i, ns});
            });
            return;
        }
        ops.emplace_back(std::forward<F>(f));
    }

    /** Run all clears; must be called outside of a parallel region. */
    void run() {
        if (ClearTimes::on()) {
            const auto t0 = std::chrono::steady_clock::now();
            pending.reserve(ops.size());
            runOps();
            auto& ct = ClearTimes::get();
            ct.wall += static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
            ct.runs++;
            for (auto& [i, ns] : pending.v) {
                auto& sl = ct.slot(ops.size(), i);
                sl.ns += ns;
                sl.calls++;
                std::uint64_t m = sl.maxns.load();
                while (ns > m && !sl.maxns.compare_exchange_weak(m, ns)) {
                }
            }
            pending.v.clear();
            return;
        }
        runOps();
    }

private:
    void runOps() {
        Times::Scope timeScope(Times::Clear);
        reaper::Scope reaperScope;  // big B-trees cleared here are freed in the background
        const int T = std::min(maxThreads(), roundTeam());
        if (ops.size() < 2 || T < 2 || !enabled()) {
            for (auto& op : ops) {
                op();
            }
            return;
        }
#ifdef _OPENMP
        // the whole team: a big tree frees its subtrees as tasks (freeInner), so a team of only
        // ops.size() threads left one big relation to one or two threads (cross-thread frees)
#pragma omp parallel num_threads(wideTeam() ? T : std::min<int>(T, static_cast<int>(ops.size())))
#pragma omp single
        {
            for (std::size_t i = 0; i < ops.size(); i++) {
#pragma omp task default(shared) firstprivate(i)
                ops[i]();
            }
        }
#endif
    }

public:
    /** SOUFFLE_CLEAR_WIDE=0: a team of one thread per clear, as before. */
    static bool wideTeam() {
        static const bool on = [] {
            const char* e = std::getenv("SOUFFLE_CLEAR_WIDE");
            return e == nullptr || std::string(e) != "0";
        }();
        return on;
    }

    static bool enabled() {
        static const bool on = [] {
            const char* e = std::getenv("SOUFFLE_CLEAR_GROUP");
            return e == nullptr || std::string(e) != "0";
        }();
        return on;
    }

private:
    std::vector<std::function<void()>> ops;
    /** SOUFFLE_CLEAR_TIMES: (op, ns) of this run; pushed by the tasks */
    struct Pending {
        std::mutex m;
        std::vector<std::pair<std::size_t, std::uint64_t>> v;
        void reserve(std::size_t n) {
            v.reserve(n);
        }
        void push_back(std::pair<std::size_t, std::uint64_t> x) {
            std::lock_guard<std::mutex> lock(m);
            v.push_back(x);
        }
    } pending;
};

}  // namespace bulk
}  // namespace souffle
