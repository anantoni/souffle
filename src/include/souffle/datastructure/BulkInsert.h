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

#include "souffle/datastructure/DupFilter.h"
#include "souffle/datastructure/HeadCheck.h"
#include "souffle/utility/ParallelUtil.h"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstddef>
#include <cstdlib>
#include <functional>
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
    std::uint64_t drainTicks = 0;    // ticks of the drain in progress (mode 4 cost)
    std::vector<Tuple> pendTmp;  // radix sort scratch of the deferred blocks
    // SOUFFLE_HCK=4: measured deferred cost of this thread's queue
    std::uint64_t roundTicks = 0; // ticks of this round's drains (sort + check)
    std::uint64_t roundIn = 0;    // candidates of this round's drains
    hck::LaneStats st;
};

template <class Tuple>
using Lanes = std::vector<Lane<Tuple>>;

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
            case 1: checkNow(lane, t, rel, ctx, post, steps); return;
            case 2:
                if (!post() || (recentBits != 0 && lane.recent.seen(t, recentBits))) {
                    return;
                }
                deferTo(lane, t, rel, hck::block());
                return;
            case 4: {
                // fast paths of mode 4 (the site's way for this round is chosen, no sample due)
                hck::SiteLane* sl = site.lane(i);
                if (sl != nullptr && sl->gen == gen) {
                    if (sl->defer) {
                        if (((sl->tick + 1) & 65535) >= 32) {
                            sl->tick++;
                            if (post() && !(recentBits != 0 && lane.recent.seen(t, recentBits))) {
                                deferTo(lane, t, rel, hck::costBlock());
                            }
                            return;
                        }
                    } else if (((sl->tick + 1) & 63) != 0) {
                        sl->tick++;
                        checkNow(lane, t, rel, ctx, post, steps);
                        return;
                    }
                }
                pushCost(lane, i, t, rel, ctx, site, post, steps);
                return;
            }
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

    /** The head check at the push (mode 1). */
    template <class Rel, class Ctx, class Post>
    void checkNow(Lane<Tuple>& lane, const Tuple& t, const Rel& rel, Ctx& ctx, Post& post, std::uint64_t* steps) {
        if (hck::recentFirst() && recentBits != 0) {
            // the recent table holds only tuples that are in rel or already buffered
            if (lane.recent.has(t)) {
                return;
            }
            if (rel.containsFinger(t, ctx, steps)) {
                lane.recent.put(t, recentBits);
                return;
            }
            if (post()) {
                lane.recent.put(t, recentBits);
                lane.v.push_back(t);
            }
            return;
        }
        if (!rel.containsFinger(t, ctx, steps) && post()) {
            push(t);
        }
    }

    /**
     * Mode 4 (measured cost), slow path: the first push of a site's thread in a round (the site's
     * way for the round is chosen once for all threads, see hck::Site::decide), and the timed
     * samples. Checks at the push as mode 1 or defers in sorted blocks as mode 2.
     */
    template <class Rel, class Ctx, class Post>
    __attribute__((noinline)) void pushCost(Lane<Tuple>& lane, std::size_t i, const Tuple& t, const Rel& rel,
            Ctx& ctx, hck::Site& site, Post& post, std::uint64_t* steps) {
        hck::SiteLane* sl = site.lane(i);
        if (sl == nullptr) {
            if (!rel.containsFinger(t, ctx, steps) && post()) {
                push(t);
            }
            return;
        }
        if (sl->gen != gen) {
            // hand this thread's samples of its last round to the site, then take the round's way
            site.fold(sl->immTicks, sl->immCnt, sl->tick - sl->tick0);
            sl->immTicks = sl->immCnt = 0;
            sl->tick0 = sl->tick;
            sl->gen = gen;
            sl->defer = site.decide(gen, defEst, defGen, threads());
            lane.st.costRounds[sl->defer ? 1 : 0]++;
        }
        if (!sl->defer) {
            // as mode 1; every 64th check is timed
            sl->tick++;
            const std::uint64_t t0 = hck::ticks();
            const bool rf = hck::recentFirst() && recentBits != 0;
            if (rf && lane.recent.has(t)) {
                return;
            }
            const bool in = rel.containsFinger(t, ctx, steps);
            sl->immTicks += hck::ticks() - t0;
            sl->immCnt++;
            if (in) {
                if (rf) {
                    lane.recent.put(t, recentBits);
                }
                return;
            }
            if (post()) {
                if (rf) {
                    lane.recent.put(t, recentBits);
                    lane.v.push_back(t);
                } else {
                    push(t);
                }
            }
            return;
        }
        // deferring (as mode 2); a burst of 32 checks at the push every 65536 candidates keeps the
        // immediate cost measured (consecutive, so the finger search keeps its locality; the
        // first check of a burst only warms the finger and is not timed)
        const std::uint32_t k = ++sl->tick & 65535;
        if (k < 32) {
            bool in;
            if (k == 0) {
                in = rel.containsFinger(t, ctx, steps);
            } else {
                const std::uint64_t t0 = hck::ticks();
                in = rel.containsFinger(t, ctx, steps);
                sl->immTicks += hck::ticks() - t0;
                sl->immCnt++;
            }
            if (!in && post()) {
                push(t);
            }
            return;
        }
        if (!post() || (recentBits != 0 && lane.recent.seen(t, recentBits))) {
            return;
        }
        deferTo(lane, t, rel, hck::costBlock());
    }

    std::size_t threads() const {
        return lanes.size();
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
#pragma omp taskloop default(shared) grainsize(1)
            for (std::size_t l = 0; l < L; l++) {
                sortLane(l);
            }
        } else {
#pragma omp parallel for schedule(dynamic, 1) num_threads(static_cast<int>(L))
            for (std::size_t l = 0; l < L; l++) {
                sortLane(l);
            }
        }
        constexpr std::size_t C = 4096;
        struct Chunk {
            std::size_t lane, b, e;
            std::vector<Tuple> out;
            std::uint64_t ticks = 0;
        };
        std::vector<Chunk> chunks;
        for (std::size_t l = 0; l < L; l++) {
            const std::size_t m = lanes[l].pend.size();
            for (std::size_t b = 0; b < m; b += C) {
                chunks.push_back(Chunk{l, b, std::min(m, b + C), {}, 0});
            }
        }
        const std::size_t K = chunks.size();
        const bool cost = hck::mode() == 4;
        auto checkChunk = [&](std::size_t c) {
            Chunk& ch = chunks[c];
            const std::uint64_t t0 = cost ? hck::ticks() : 0;
            lanes[ch.lane].pendCheck(lanes[ch.lane], ch.b, ch.e, ch.out);
            if (cost) {
                ch.ticks = hck::ticks() - t0;
            }
        };
        if (tasked) {
#pragma omp taskloop default(shared) grainsize(1)
            for (std::size_t c = 0; c < K; c++) {
                checkChunk(c);
            }
        } else {
#pragma omp parallel for schedule(dynamic, 1) num_threads(static_cast<int>(L))
            for (std::size_t c = 0; c < K; c++) {
                checkChunk(c);
            }
        }
        for (auto& ch : chunks) {
            auto& lane = lanes[ch.lane];
            lane.v.insert(lane.v.end(), ch.out.begin(), ch.out.end());
            lane.drainTicks += ch.ticks;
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

private:
    /** Sort the lane's candidates in rel's master order, drop repeats, keep those not in rel. */
    template <class Rel>
    static void drainPending(Lane<Tuple>& lane) {
        sortPending<Rel>(lane);
        const std::uint64_t t0 = hck::mode() == 4 ? hck::ticks() : 0;
        checkPending<Rel>(lane, 0, lane.pend.size(), lane.v);
        if (hck::mode() == 4) {
            lane.drainTicks += hck::ticks() - t0;
        }
        finishDrain(lane);
    }

    /** Drain step 1: sort the lane's candidates in rel's master order and drop repeats. */
    template <class Rel>
    static void sortPending(Lane<Tuple>& lane) {
        auto& p = lane.pend;
        auto& rel = const_cast<Rel&>(*static_cast<const Rel*>(lane.pendRel));
        const std::uint64_t c0 = hck::mode() == 4 ? hck::ticks() : 0;
        lane.pendIn = p.size();
        rel.bulkWithIndex(Rel::BulkMasterIndex, [&](auto& /* ind */, const auto& cmp) {
            detail::sortRunTmp(p, cmp, lane.pendTmp);
            p.erase(std::unique(p.begin(), p.end(), [&](const Tuple& a, const Tuple& b) { return cmp.equal(a, b); }),
                    p.end());
        });
        lane.drainTicks = hck::mode() == 4 ? hck::ticks() - c0 : 0;
    }

    /** Drain step 2: append the sorted candidates p[b, e) that rel does not hold to out. */
    template <class Rel>
    static void checkPending(Lane<Tuple>& lane, std::size_t b, std::size_t e, std::vector<Tuple>& out) {
        const auto& p = lane.pend;
        auto& rel = const_cast<Rel&>(*static_cast<const Rel*>(lane.pendRel));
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

    /** Drain step 3: clear the queue, count the drain and its cost (mode 4). */
    static void finishDrain(Lane<Tuple>& lane) {
        if (hck::statsOn()) {
            lane.st.drains++;
            lane.st.in += lane.pendIn;
            lane.st.uniq += lane.pend.size();
        }
        lane.roundTicks += lane.drainTicks;
        lane.roundIn += lane.pendIn;
        lane.pend.clear();
        lane.pendIn = 0;
    }

    /** Mode 4: the round's deferred cost per candidate over all lanes (before the flush). */
    void closeRound() {
        std::uint64_t tk = 0;
        std::uint64_t in = 0;
        for (auto& l : lanes) {
            tk += l.roundTicks;
            in += l.roundIn;
            l.roundTicks = l.roundIn = 0;
        }
        if (in >= 4096) {
            const double x = static_cast<double>(tk) / static_cast<double>(in);
            defEst = defEst < 0 ? x : 0.5 * (defEst + x);
            defGen = gen;
        }
    }

    Lanes<Tuple> lanes;
    const unsigned recentBits;
    std::uint32_t gen = 1;  // flushes so far + 1: the round of mode 4 head checks
    double defEst = -1;     // mode 4: ticks per deferred candidate (sort + check), -1 = not measured
    std::uint32_t defGen = 0;  // the round that last measured defEst
};

namespace detail {

/** P-1 splitters in comparator order, sampled from the lanes. */
template <class Tuple, class Cmp>
void sampleSplitters(std::vector<Tuple>& split, const Lanes<Tuple>& src, std::size_t P, const Cmp& cmp) {
    std::size_t n = 0;
    for (const auto& lane : src) {
        n += lane.v.size();
    }
    std::vector<Tuple> sample;
    const std::size_t stride = std::max<std::size_t>(1, n / (64 * P));
    for (const auto& lane : src) {
        const auto& v = lane.v;
        for (std::size_t i = 0; i < v.size(); i += stride) {
            sample.push_back(v[i]);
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
 * The partitioned insert, in one parallel region of lanes.size() threads.
 * If part is not null, its chunks are first copied into the lanes (by all threads).
 * All lanes are left empty (capacity kept).
 */
template <class Rel, class Tuple, class Part>
void partitionedInsert(Rel& rel, Lanes<Tuple>& lanes, const Part* part) {
    constexpr std::size_t K = Rel::BulkIndexCount;
    constexpr std::size_t M = Rel::BulkMasterIndex;
    const std::size_t T = lanes.size();
    const std::size_t P = T * rangesPerThread();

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

#pragma omp parallel num_threads(static_cast<int>(T))
    {
        if (part != nullptr) {
            auto& mine = lanes[static_cast<std::size_t>(threadIndex())].v;
#pragma omp for schedule(dynamic)
            for (std::size_t c = 0; c < part->size(); c++) {
                for (const auto& x : (*part)[c]) {
                    mine.push_back(x);
                }
            }
        }
#pragma omp single
        {
            rel.bulkWithIndex(M, [&](auto& /* ind */, const auto& cmp) {
                sampleSplitters(masterSplit, lanes, P, cmp);
            });
            for (std::size_t k = 0; k < K; k++) {
                if (k != M) {
                    sbuckets[k].assign(P, std::vector<std::vector<Tuple>>(P));
                }
            }
        }
        // bucket each lane by master key range
#pragma omp for schedule(dynamic, 1)
        for (std::size_t l = 0; l < T; l++) {
            rel.bulkWithIndex(M, [&](auto& /* ind */, const auto& cmp) {
                if (part == nullptr) {
                    dedupLane(lanes[l].v, cmp);
                }
                auto& mine = buckets[l];
                for (const Tuple& x : lanes[l].v) {
                    mine[bucketOf(masterSplit, x, cmp)].push_back(x);
                }
            });
            lanes[l].v.clear();
        }
        // master index: sort each range, insert, keep the tuples that were new
        if (load) {
            // empty master index: sort and deduplicate every range, then build the tree
#pragma omp for schedule(dynamic, 1)
            for (std::size_t p = 0; p < P; p++) {
                gather(runs[p].v, buckets, p);
                sortUniqueRun(rel, runs[p].v);
            }
#pragma omp single
            loadRuns(rel, runs, part != nullptr ? mergeLoadFill() : 100u);
        } else
#pragma omp for schedule(dynamic, 1)
        for (std::size_t p = 0; p < P; p++) {
            auto& run = runs[p].v;
            gather(run, buckets, p);
            rel.bulkWithIndex(M, [&](auto& ind, const auto& cmp) {
                using Ind = std::remove_reference_t<decltype(ind)>;
                sortRun(run, cmp);
                typename Ind::operation_hints hints;
                std::size_t w = 0;
                for (std::size_t i = 0; i < run.size(); i++) {
                    if (ind.insert(run[i], hints)) {
                        run[w++] = run[i];
                    }
                }
                run.resize(w);
            });
        }
        if constexpr (K > 1) {
            // splitters of every secondary index, sampled from the new tuples
#pragma omp for schedule(dynamic, 1)
            for (std::size_t k = 0; k < K; k++) {
                if (k != M) {
                    rel.bulkWithIndex(k, [&](auto& /* ind */, const auto& cmp) {
                        sampleSplitters(split[k], runs, P, cmp);
                    });
                }
            }
            // bucket the new tuples of range p by every secondary index
#pragma omp for schedule(dynamic, 1)
            for (std::size_t p = 0; p < P; p++) {
                for (std::size_t k = 0; k < K; k++) {
                    if (k == M) {
                        continue;
                    }
                    rel.bulkWithIndex(k, [&](auto& /* ind */, const auto& cmp) {
                        auto& mine = sbuckets[k][p];
                        for (const Tuple& x : runs[p].v) {
                            mine[bucketOf(split[k], x, cmp)].push_back(x);
                        }
                    });
                }
            }
            // sort and insert each (index, range) pair
#pragma omp for schedule(dynamic, 1)
            for (std::size_t kq = 0; kq < K * P; kq++) {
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
                    for (const Tuple& x : run) {
                        ind.insert(x, hints);
                    }
                });
            }
            // build the empty secondary indexes (leaves filled by tasks of this team)
#pragma omp single
            for (std::size_t k = 0; k < K; k++) {
                if (sload[k] != 0) {
                    loadRuns(rel, sruns[k], 100u, k);
                }
            }
        }
    }
}

}  // namespace detail

/**
 * Insert the buffered tuples into rel and empty the buffer. Small batches are inserted
 * by the calling thread. Must be called outside of a parallel region.
 */
template <class Rel, class Tuple>
void flush(Rel& rel, InsertBuffer<Tuple>& buf) {
    Times::Scope timeScope(Times::Flush);
    buf.drainAll(false);
    auto& lanes = buf.getLanes();
    std::size_t n = 0;
    for (const auto& l : lanes) {
        n += l.v.size();
    }
    if (n == 0) {
        return;
    }
    dup::touch(rel);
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
    detail::partitionedInsert(rel, lanes, static_cast<const std::vector<std::vector<Tuple>>*>(nullptr));
}

/**
 * Insert all tuples of src into dst (same arity; src is not changed). Small sources are
 * inserted by the calling thread. Must be called outside of a parallel region.
 */
template <class Dst, class Src>
void merge(Dst& dst, const Src& src) {
    Times::Scope timeScope(Times::Merge);
    using Tuple = typename Dst::t_tuple;
    const std::size_t minTuples = std::max<std::size_t>(minParallelTuples(), 2);
    const int T = maxThreads();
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
    if (n < minTuples || T < 2) {
        auto ctx = dst.createContext();
        for (const auto& x : src) {
            dst.insert(x, ctx);
        }
    } else {
        Lanes<Tuple> lanes(static_cast<std::size_t>(T));
        detail::partitionedInsert(dst, lanes, &part);
    }
    dup::endMerge(dst, src);
}


namespace detail {

/**
 * The partitioned insert as OpenMP tasks: the same phases as partitionedInsert(), each a task
 * loop, called from a task inside a parallel region of lanes.size() threads. While a phase of
 * one operation waits for its last range, the other threads run tasks of other operations.
 */
template <class Rel, class Tuple, class Part>
void partitionedInsertTasked(Rel& rel, Lanes<Tuple>& lanes, const Part* part) {
#ifdef _OPENMP
    constexpr std::size_t K = Rel::BulkIndexCount;
    constexpr std::size_t M = Rel::BulkMasterIndex;
    const std::size_t T = lanes.size();
    const std::size_t P = T * rangesPerThread();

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

    if (part != nullptr) {
        // copy the chunks into the lane of the thread that runs the task
#pragma omp taskloop default(shared) grainsize(1)
        for (std::size_t c = 0; c < part->size(); c++) {
            auto& mine = lanes[static_cast<std::size_t>(threadIndex())].v;
            for (const auto& x : (*part)[c]) {
                mine.push_back(x);
            }
        }
    }
    rel.bulkWithIndex(M, [&](auto& /* ind */, const auto& cmp) { sampleSplitters(masterSplit, lanes, P, cmp); });
    for (std::size_t k = 0; k < K; k++) {
        if (k != M) {
            sbuckets[k].assign(P, std::vector<std::vector<Tuple>>(P));
        }
    }
#pragma omp taskloop default(shared) grainsize(1)
    for (std::size_t l = 0; l < T; l++) {
        rel.bulkWithIndex(M, [&](auto& /* ind */, const auto& cmp) {
            if (part == nullptr) {
                dedupLane(lanes[l].v, cmp);
            }
            auto& mine = buckets[l];
            for (const Tuple& x : lanes[l].v) {
                mine[bucketOf(masterSplit, x, cmp)].push_back(x);
            }
        });
        lanes[l].v.clear();
    }
    if (load) {
#pragma omp taskloop default(shared) grainsize(1)
        for (std::size_t p = 0; p < P; p++) {
            gather(runs[p].v, buckets, p);
            sortUniqueRun(rel, runs[p].v);
        }
        loadRuns(rel, runs, part != nullptr ? mergeLoadFill() : 100u);
    } else
#pragma omp taskloop default(shared) grainsize(1)
    for (std::size_t p = 0; p < P; p++) {
        auto& run = runs[p].v;
        gather(run, buckets, p);
        rel.bulkWithIndex(M, [&](auto& ind, const auto& cmp) {
            using Ind = std::remove_reference_t<decltype(ind)>;
            sortRun(run, cmp);
            typename Ind::operation_hints hints;
            std::size_t w = 0;
            for (std::size_t i = 0; i < run.size(); i++) {
                if (ind.insert(run[i], hints)) {
                    run[w++] = run[i];
                }
            }
            run.resize(w);
        });
    }
    if constexpr (K > 1) {
        for (std::size_t k = 0; k < K; k++) {
            if (k != M) {
                rel.bulkWithIndex(k, [&](auto& /* ind */, const auto& cmp) { sampleSplitters(split[k], runs, P, cmp); });
            }
        }
#pragma omp taskloop default(shared) grainsize(1)
        for (std::size_t p = 0; p < P; p++) {
            for (std::size_t k = 0; k < K; k++) {
                if (k == M) {
                    continue;
                }
                rel.bulkWithIndex(k, [&](auto& /* ind */, const auto& cmp) {
                    auto& mine = sbuckets[k][p];
                    for (const Tuple& x : runs[p].v) {
                        mine[bucketOf(split[k], x, cmp)].push_back(x);
                    }
                });
            }
        }
#pragma omp taskloop default(shared) grainsize(1)
        for (std::size_t kq = 0; kq < K * P; kq++) {
            const std::size_t k = kq / P;
            const std::size_t q = kq % P;
            if (k == M) {
                continue;
            }
            std::vector<Tuple> run;
            gather(run, sbuckets[k], q);
            rel.bulkWithIndex(k, [&](auto& ind, const auto& cmp) {
                using Ind = std::remove_reference_t<decltype(ind)>;
                sortRun(run, cmp);
                typename Ind::operation_hints hints;
                for (const Tuple& x : run) {
                    ind.insert(x, hints);
                }
            });
        }
    }
#else
    partitionedInsert(rel, lanes, part);
#endif
}

}  // namespace detail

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
        hasFlush = true;
        ops.push_back([&rel, &buf](bool tasked) {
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
            detail::partitionedInsertTasked(rel, lanes, static_cast<const std::vector<std::vector<Tuple>>*>(nullptr));
        });
    }

    template <class Dst, class Src>
    void merge(Dst& dst, const Src& src) {
        ops.push_back([&dst, &src](bool tasked) {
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
            if (n < minTuples) {
                auto ctx = dst.createContext();
                for (const auto& x : src) {
                    dst.insert(x, ctx);
                }
            } else {
                Lanes<Tuple> lanes(static_cast<std::size_t>(maxThreads()));
                detail::partitionedInsertTasked(dst, lanes, &part);
            }
            dup::endMerge(dst, src);
        });
    }

    /** Run all operations; must be called outside of a parallel region. */
    void run() {
        Times::Scope timeScope(hasFlush ? Times::Flush : Times::Merge);
        const int T = maxThreads();
        if (ops.size() < 2 || T < 2 || !enabled() || (mergesOnly && !mergesEnabled())) {
            for (auto& op : ops) {
                op(false);
            }
            return;
        }
#ifdef _OPENMP
#pragma omp parallel num_threads(T)
#pragma omp single
        {
            for (std::size_t i = 0; i < ops.size(); i++) {
#pragma omp task default(shared) firstprivate(i)
                ops[i](true);
            }
        }
#endif
    }

    static bool enabled() {
        static const bool on = [] {
            const char* e = std::getenv("SOUFFLE_BULK_GROUP");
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
    std::vector<std::function<void(bool)>> ops;
    bool mergesOnly = false;
    bool hasFlush = false;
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
        ops.emplace_back(std::forward<F>(f));
    }

    /** Run all clears; must be called outside of a parallel region. */
    void run() {
        Times::Scope timeScope(Times::Clear);
        const int T = maxThreads();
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
};

}  // namespace bulk
}  // namespace souffle
