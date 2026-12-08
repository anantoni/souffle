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
#include "souffle/utility/ParallelUtil.h"
#include <algorithm>
#include <cassert>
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

/** One thread's tuples, on its own cache lines. */
template <class Tuple>
struct alignas(64) Lane {
    std::vector<Tuple> v;
    dup::RecentTable<Tuple> recent;  // insert buffers only (SOUFFLE_DUP_RECENT)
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

    /** The lanes, for a flush: the recent-push tables forget their tuples. */
    Lanes<Tuple>& getLanes() {
        if (recentBits != 0) {
            for (auto& l : lanes) {
                l.recent.reset();
            }
        }
        return lanes;
    }

private:
    Lanes<Tuple> lanes;
    const unsigned recentBits;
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

template <class Tuple, class Cmp>
void sortRun(std::vector<Tuple>& run, const Cmp& cmp) {
    std::sort(run.begin(), run.end(), [&](const Tuple& a, const Tuple& b) { return cmp.less(a, b); });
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
    const std::size_t P = T;

    std::vector<Tuple> masterSplit;
    // buckets[l][p]: tuples of lane l in key range p of the master index
    std::vector<std::vector<std::vector<Tuple>>> buckets(T, std::vector<std::vector<Tuple>>(P));
    // runs[p]: key range p of the master index, sorted; after the master insert only the new tuples
    Lanes<Tuple> runs(P);
    // secondary indexes: splitters and buckets [k][p][q]
    std::vector<std::vector<Tuple>> split(K);
    std::vector<std::vector<std::vector<std::vector<Tuple>>>> sbuckets(K);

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
#pragma omp for schedule(dynamic, 1) nowait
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
    }
}

}  // namespace detail

/**
 * Insert the buffered tuples into rel and empty the buffer. Small batches are inserted
 * by the calling thread. Must be called outside of a parallel region.
 */
template <class Rel, class Tuple>
void flush(Rel& rel, InsertBuffer<Tuple>& buf) {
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
    const std::size_t P = T;

    std::vector<Tuple> masterSplit;
    std::vector<std::vector<std::vector<Tuple>>> buckets(T, std::vector<std::vector<Tuple>>(P));
    Lanes<Tuple> runs(P);
    std::vector<std::vector<Tuple>> split(K);
    std::vector<std::vector<std::vector<std::vector<Tuple>>>> sbuckets(K);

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
    template <class Rel, class Tuple>
    void flush(Rel& rel, InsertBuffer<Tuple>& buf) {
        ops.push_back([&rel, &buf](bool tasked) {
            if (!tasked) {
                bulk::flush(rel, buf);
                return;
            }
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
        const int T = maxThreads();
        if (ops.size() < 2 || T < 2 || !enabled()) {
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

private:
    std::vector<std::function<void(bool)>> ops;
};

}  // namespace bulk
}  // namespace souffle
