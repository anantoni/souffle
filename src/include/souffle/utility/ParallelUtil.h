/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2013, 2015, Oracle and/or its affiliates. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file ParallelUtil.h
 *
 * A set of utilities abstracting from the underlying parallel library.
 * Currently supported APIs: OpenMP and Cilk
 *
 ***********************************************************************/

#pragma once

#include "souffle/utility/RoundTeam.h"

#include "souffle/utility/Iteration.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <new>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

// https://bugs.llvm.org/show_bug.cgi?id=41423
#if defined(__cpp_lib_hardware_interference_size) && (__cpp_lib_hardware_interference_size != 201703L)
using std::hardware_constructive_interference_size;
using std::hardware_destructive_interference_size;
#else
// 64 bytes on x86-64 │ L1_CACHE_BYTES │ L1_CACHE_SHIFT │ __cacheline_aligned │
// ...
constexpr std::size_t hardware_constructive_interference_size = 2 * sizeof(max_align_t);
constexpr std::size_t hardware_destructive_interference_size = 2 * sizeof(max_align_t);
#endif

#ifdef _OPENMP

/**
 * Implementation of parallel control flow constructs utilizing OpenMP
 */

#include <omp.h>

#ifdef __APPLE__
#define pthread_yield pthread_yield_np
#elif !defined(_MSC_VER)
#include <sched.h>
// pthread_yield is deprecated and should be replaced by sched_yield
#define pthread_yield sched_yield
#elif defined _MSC_VER
#include <thread>
#define NOMINMAX
#include <windows.h>
#define pthread_yield std::this_thread::yield
#endif

#ifdef _MSC_VER
// support for a parallel region
#define PARALLEL_START __pragma(omp parallel num_threads(souffle::roundTeam())) {
#define PARALLEL_START_IF(cond) __pragma(omp parallel if (cond) num_threads(souffle::roundTeam())) {
#define PARALLEL_END }

// support for parallel loops
#define pfor __pragma(omp for schedule(dynamic)) for
#define pfor_nowait __pragma(omp for schedule(dynamic) nowait) for
#else
// support for a parallel region
#define PARALLEL_START _Pragma("omp parallel num_threads(souffle::roundTeam())") {
#define SOUFFLE_PRAGMA_(x) _Pragma(#x)
// parallel region that runs on one thread when the loop has too few chunks to be worth forking,
// or when its outer relation is small and this site's small loops have run fast on one thread
// (souffle::ParGate); the gate and its scope are block-scope objects of the enclosing block
#define PARALLEL_START_IF(cond)                                                            \
    static souffle::ParGate souffleParGate_;                                               \
    souffle::ParGate::Scope souffleParScope_(souffleParGate_, (cond));                     \
    SOUFFLE_PRAGMA_(omp parallel if (souffleParScope_.fork()) num_threads(souffle::roundTeam())) {
#define PARALLEL_END }

// support for parallel loops
#define pfor _Pragma("omp for schedule(dynamic)") for
// a parallel loop that is the last statement of its parallel region: the barrier at the end of
// the region already waits for every thread, so the loop's own barrier is dropped
#define pfor_nowait _Pragma("omp for schedule(dynamic) nowait") for
#endif

// spawn and sync are processed sequentially (overhead to expensive)
#define task_spawn
#define task_sync

// section start / end => corresponding OpenMP pragmas
// NOTE: disabled since it causes performance losses
// #define SECTIONS_START _Pragma("omp parallel sections") {
// NOTE: we stick to flat-level parallelism since it is faster due to thread pooling
#define SECTIONS_START {
#define SECTIONS_END }

// the markers for a single section
// #define SECTION_START _Pragma("omp section") {
#define SECTION_START {
#define SECTION_END }

// a macro to create an operation context
#define CREATE_OP_CONTEXT(NAME, INIT) [[maybe_unused]] auto NAME = INIT;
#define READ_OP_CONTEXT(NAME) NAME

#else

// support for a parallel region => sequential execution
#define PARALLEL_START {
#define PARALLEL_START_IF(cond) {
#define PARALLEL_END }

// support for parallel loops => simple sequential loop
#define pfor for
#define pfor_nowait for

// spawn and sync not supported
#define task_spawn
#define task_sync

// sections are processed sequentially
#define SECTIONS_START {
#define SECTIONS_END }

// sections are inlined
#define SECTION_START {
#define SECTION_END }

// a macro to create an operation context
#define CREATE_OP_CONTEXT(NAME, INIT) [[maybe_unused]] auto NAME = INIT;
#define READ_OP_CONTEXT(NAME) NAME

// mark es sequential
#define IS_SEQUENTIAL

#endif

#ifndef IS_SEQUENTIAL
#define IS_PARALLEL
#endif

#ifdef IS_PARALLEL
#include <mutex>
#include <vector>
#define MAX_THREADS (omp_get_max_threads())
#else
#define MAX_THREADS (1)
#endif

#include <cstdlib>
#ifndef SOUFFLE_PAR_MIN_TUPLES_DEFAULT
#define SOUFFLE_PAR_MIN_TUPLES_DEFAULT 1
#endif
namespace souffle {

/** Relation contexts with a probe memo (generated B-tree relations): a member memoOn. */
template <class C, class = void>
struct HasProbeMemo : std::false_type {};
template <class C>
struct HasProbeMemo<C, std::void_t<decltype(std::declval<C&>().memoOn)>> : std::true_type {};

/** Probe memo switch (env SOUFFLE_PROBE_MEMO=0: off). */
inline bool probeMemoOn() {
    static const bool v = [] {
        const char* e = std::getenv("SOUFFLE_PROBE_MEMO");
        return e == nullptr || !(e[0] == '0' && e[1] == '\0');
    }();
    return v;
}

/**
 * Turn on the probe memo of a relation context: a range lookup with the same bounds as the
 * previous lookup of the context returns the previous range without searching the index. The
 * synthesiser calls this only for relations that the query does not write, so the index does not
 * change while the context lives.
 */
template <class C>
inline void enableProbeMemo(C& c) {
    if constexpr (HasProbeMemo<C>::value) {
        c.memoOn = probeMemoOn();
    }
}
/** Minimum number of partition chunks for a parallel loop to fork threads (env SOUFFLE_PAR_MIN_CHUNKS, default 0). */
inline std::size_t parallelMinChunks() {
    static const std::size_t v = [] {
        const char* e = std::getenv("SOUFFLE_PAR_MIN_CHUNKS");
        return e ? static_cast<std::size_t>(std::strtoull(e, nullptr, 10)) : std::size_t(0);
    }();
    return v;
}

/**
 * Minimum number of tuples for a parallel loop to fork threads (env SOUFFLE_PAR_MIN_TUPLES).
 * Forking a team and joining it costs tens of microseconds, more than a loop over a handful
 * of outer tuples usually does.
 */
inline std::size_t parallelMinTuples() {
    static const std::size_t v = [] {
        const char* e = std::getenv("SOUFFLE_PAR_MIN_TUPLES");
        return e ? static_cast<std::size_t>(std::strtoull(e, nullptr, 10)) : std::size_t(SOUFFLE_PAR_MIN_TUPLES_DEFAULT);
    }();
    return v;
}

/**
 * Outer tuples below which a loop counts as small for ParGate (env SOUFFLE_PAR_SMALL_OUTER,
 * default 32; 0 turns the gate off: every loop that is worth forking forks).
 */
inline std::size_t parallelSmallOuter() {
    static const std::size_t v = [] {
        const char* e = std::getenv("SOUFFLE_PAR_SMALL_OUTER");
        return e ? static_cast<std::size_t>(std::strtoull(e, nullptr, 10)) : std::size_t(32);
    }();
    return v;
}

/**
 * Wall time per thread of the team, in ns, that a one-thread run of a small loop may take
 * (env SOUFFLE_PAR_SMALL_NS, default 1500: 96 us with 64 threads, 24 us with 16), about what
 * starting and ending a parallel region of that team costs with passive waiting.
 */
inline std::uint64_t parallelSmallNsPerThread() {
    static const std::uint64_t v = [] {
        const char* e = std::getenv("SOUFFLE_PAR_SMALL_NS");
        return e ? static_cast<std::uint64_t>(std::strtoull(e, nullptr, 10)) : std::uint64_t(1500);
    }();
    return v;
}

namespace detail {
/** Set by parallelWorthIt(): whether the partition it last looked at on this thread was small. */
inline thread_local bool parallelLastSmall = false;
}  // namespace detail

/**
 * Whether a parallel loop over the given partition (a list of tuple ranges) is worth forking:
 * at least parallelMinChunks() chunks and parallelMinTuples() tuples. Tuples are counted only up
 * to the larger of that threshold and parallelSmallOuter(), so the check stays cheap for large
 * relations; whether the partition is small is left for ParGate.
 */
template <class Partition>
inline bool parallelWorthIt(const Partition& part) {
    detail::parallelLastSmall = false;
    if (part.empty() || part.size() < parallelMinChunks()) {
        return false;
    }
    const std::size_t minTuples = parallelMinTuples();
    const std::size_t small = parallelSmallOuter();
    const std::size_t limit = std::max(minTuples, small);
    if (part.size() >= limit) {
        return true;  // every chunk holds at least one tuple
    }
    std::size_t n = 0;
    for (const auto& chunk : part) {
        for (auto it = chunk.begin(); it != chunk.end(); ++it) {
            if (++n >= limit) {
                return true;
            }
        }
    }
    detail::parallelLastSmall = n < small;
    return n >= minTuples;
}

/**
 * Team or one thread for the loop of one PARALLEL_START_IF site (a static object per site).
 *
 * With passive waiting, starting a parallel region wakes every thread of the team one after the
 * other and ending it puts them back to sleep: about 70-100 us with 64 threads, more than a loop
 * over a few outer tuples often takes on one thread. A loop over fewer than parallelSmallOuter()
 * outer tuples runs on the thread that reaches it, and is timed. If such a run took longer than
 * parallelSmallNsPerThread() times the team size, the site's small loops are worth a team: the
 * next 64 of them fork (then 128, ... up to 4096 after further slow runs) before one is tried on
 * one thread again. So a site whose few outer tuples have large inner ranges loses at most one
 * one-thread run per such stretch. Only the thread that runs the fixpoint loop touches a gate.
 */
class ParGate {
public:
    class Scope {
    public:
        Scope(ParGate& g, bool worth) : gate(g), team(worth) {
            if (worth && detail::parallelLastSmall && g.serialTurn()) {
                team = false;
                serial = true;
                t0 = nowNs();
            }
            detail::parallelLastSmall = false;
        }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
        ~Scope() {
            if (serial) {
                gate.serialDone(nowNs() - t0);
            }
        }
        /** Whether the region forks a team. */
        bool fork() const {
            return team;
        }

    private:
        ParGate& gate;
        bool team;
        bool serial = false;
        std::uint64_t t0 = 0;
    };

private:
    static std::uint64_t nowNs() {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                                                  .count());
    }

    /** Whether this small loop runs on one thread (else it forks and counts down the stretch). */
    bool serialTurn() {
        if (skip > 0) {
            --skip;
            return false;
        }
        return true;
    }

    void serialDone(std::uint64_t ns) {
        if (ns > parallelSmallNsPerThread() * static_cast<std::uint64_t>(roundTeam())) {
            skip = backoff;
            backoff = std::min<std::uint32_t>(backoff * 2, 4096);
        }
    }

    std::uint32_t skip = 0;
    std::uint32_t backoff = 64;
};

/**
 * Number of tasks for a task loop of n iterations (num_tasks clause): at most 4 per thread of
 * the current team. libgomp runs a whole task loop on the encountering thread, one task after
 * the other, when the team would then hold more than 64 queued tasks per thread; with
 * grainsize(1) a loop over many items (e.g. the leaves of a bulk-loaded B-tree) so ran serially.
 */
inline std::size_t boundedTasks(std::size_t n) {
#ifdef _OPENMP
    const std::size_t cap = 4 * static_cast<std::size_t>(std::max(1, omp_get_num_threads()));
#else
    const std::size_t cap = 1;
#endif
    return std::max<std::size_t>(1, std::min(n, cap));
}
}  // namespace souffle

namespace souffle {
/**
 * Block size of a SplittingLoop (env SOUFFLE_PAR_SPLIT_BLOCK, default 2): a running range is
 * checked for idle threads after every block of this many outer tuples, and a range is split
 * only if at least two blocks remain. 0 turns splitting off (plain dynamic chunk schedule).
 */
inline std::size_t parallelSplitBlock() {
    static const std::size_t v = [] {
        const char* e = std::getenv("SOUFFLE_PAR_SPLIT_BLOCK");
        return e ? static_cast<std::size_t>(std::strtoull(e, nullptr, 10)) : std::size_t(2);
    }();
    return v;
}

/**
 * The counters of a SplittingLoop that the threads helping it share: idle threads, threads at
 * work, ranges on offer, sleeping threads. A plain SplittingLoop has its own; the loops of a
 * RuleGroup share the group's, so that a thread idle in one rule helps the others.
 */
struct SplitState {
    alignas(hardware_destructive_interference_size) std::atomic<int> idle{0};
    std::atomic<int> working{0};
    std::atomic<int> offered{0};
    std::atomic<int> sleepers{0};
    std::mutex mutex;
    std::condition_variable wakeup;

    /** Pause iterations an idle thread spins before it sleeps on the condition variable. */
    static constexpr unsigned spinLimit = 4096;

    /**
     * Ends a stretch of work. The last working thread wakes sleeping idle threads so they can
     * leave. The atomics are sequentially consistent: either this thread sees a sleeper
     * registered, or the sleeper sees working == 0 before it waits.
     */
    void stopWorking() {
        if (working.fetch_sub(1) == 1 && sleepers.load() > 0) {
            std::lock_guard<std::mutex> lock(mutex);
            wakeup.notify_all();
        }
    }

    /** Sleeps until ready() holds; ready() is checked under the mutex that offers take. */
    template <class Ready>
    void sleepUntil(Ready&& ready) {
        std::unique_lock<std::mutex> lock(mutex);
        sleepers.fetch_add(1);
        wakeup.wait(lock, ready);
        sleepers.fetch_sub(1);
    }

    static void pause() {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#endif
    }
};

/**
 * A parallel loop over a partition (a list of tuple ranges) that splits ranges in flight.
 *
 * Every thread of the team calls run(). Threads first take whole chunks from a shared counter,
 * as `omp for schedule(dynamic)` does. A chunk is processed in blocks; after each block the
 * thread checks whether threads of the team are idle (all chunks are taken). If fewer ranges are
 * on offer than threads are idle, it splits the rest of its range in half and offers the upper
 * half. Idle
 * threads take offered halves, and split them again the same way. A thread leaves run() when no
 * thread is working and nothing is offered.
 *
 * This bounds the tail of a loop whose cost is concentrated in a few chunks, as happens when
 * outer tuples with large inner ranges are next to each other in index order. When the load is
 * balanced, nothing is split and the extra cost is one relaxed load per block.
 *
 * The body is called with sub-ranges of the chunks; every tuple is passed exactly once.
 *
 * A loop that belongs to a RuleGroup shares the group's SplitState and is driven through step():
 * threads take its chunks, leave as soon as none is left (no waiting for the others), and come
 * back later to take ranges that are offered in it.
 */
/**
 * Work done in a parallel loop, for the run-time plan choice (AutoPlan.h): thread time spent in
 * the loop body, number of ranges, and the longest single range. A SplittingLoop with a cost sink
 * times every range but sums in locals and publishes once per thread visit of the loop, so the
 * shared counters are touched a few times per loop; read and reset by the chooser between rounds.
 */
struct LoopCost {
    std::atomic<std::uint64_t> ns{0};
    std::atomic<std::uint64_t> ranges{0};
    std::atomic<std::uint64_t> maxRangeNs{0};

    __attribute__((noinline)) void add(std::uint64_t sum, std::uint64_t count, std::uint64_t longest) {
        ns.fetch_add(sum, std::memory_order_relaxed);
        ranges.fetch_add(count, std::memory_order_relaxed);
        std::uint64_t m = maxRangeNs.load(std::memory_order_relaxed);
        while (longest > m && !maxRangeNs.compare_exchange_weak(m, longest, std::memory_order_relaxed)) {
        }
    }
};

/** Monotonic clock in ns for LoopCost; out of line, so a timed loop adds only a call per range read. */
__attribute__((noinline)) inline std::uint64_t loopClockNs() {
    return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
                    .count());
}

/**
 * Timed = true: the loop can time its ranges into a LoopCost (setCostSink). Only loops of rules
 * with a run-time plan choice are timed; every other loop compiles with no timing code at all.
 */
template <class Chunk, bool Timed = false>
class SplittingLoop {
    /** A sub-range of a chunk; chunk types need not be constructible from two iterators. */
    using Iter = std::decay_t<decltype(std::declval<const Chunk&>().begin())>;

public:
    /**
     * What the loop body gets: a sub-range of a chunk. A sub-range split off inside the inner
     * range of one outer tuple (splitInner) holds that one outer tuple and, in `inner`, the
     * [begin, end) of the rest of its inner range; the body resumes the inner loop there
     * (adoptInner). Only the body of the loop's own rule makes and reads these pieces, so the
     * iterator type behind `inner` is the one the body asks for.
     */
    struct Sub : range<Iter> {
        using loop_type = SplittingLoop;
        Sub(Iter a, Iter b) : range<Iter>(std::move(a), std::move(b)) {}
        std::shared_ptr<void> inner;
        SplittingLoop* loop = nullptr;

        /** Replaces [b, e) by the carried inner range, if this sub-range carries one. */
        template <class I>
        void adoptInner(I& b, I& e) const {
            if (inner) {
                const auto* p = static_cast<const std::pair<I, I>*>(inner.get());
                b = p->first;
                e = p->second;
            }
        }

        /** Cheap check, every innerSplitStride() inner tuples: are threads idle with nothing on offer? */
        bool idleWaiting() const {
            return loop != nullptr && loop->idleWaiting();
        }

        /**
         * Offers the second half of the rest [cur, end) of the inner range of the outer tuple at
         * `o` to an idle thread, if that half is worth a hand-over at the pace so far (`done`
         * inner tuples since `t0`, 0 = not started). Returns false when the rest is too small to
         * split now or later (the body stops checking this inner range).
         */
        template <class O, class I>
        bool splitInner(const O& o, I& cur, I& end, std::size_t done, std::uint64_t& t0) const {
            return loop == nullptr || loop->splitInner(o, cur, end, done, t0);
        }
    };

private:

public:
    explicit SplittingLoop(const std::vector<Chunk>& part, std::size_t block = parallelSplitBlock())
            : part(part), block(block), st(&own) {}

    /** A loop of a RuleGroup: idle and working threads are counted over the whole group. */
    SplittingLoop(const std::vector<Chunk>& part, SplitState& shared, std::size_t block = parallelSplitBlock())
            : part(part), block(block), st(&shared) {}

    /** Adds the thread time of every range to *c, published once per thread visit (AutoPlan.h); nullptr: no timing. */
    void setCostSink(LoopCost* c) {
        static_assert(Timed, "setCostSink needs SplittingLoop<Chunk, true>");
        costSink = c;
    }

    /** Number of times a range was split (for tests). */
    std::size_t splits() const {
        return pool_pushes;
    }

    template <class Body>
    void run(Body&& body) {
        Tally tally(Timed ? costSink : nullptr);
        st->working.fetch_add(1);
        for (std::size_t i = next.fetch_add(1); i < part.size(); i = next.fetch_add(1)) {
            timed(Sub(part[i].begin(), part[i].end()), body, tally);
        }
        st->stopWorking();
        if (block == 0) {
            tally.publish();
            return;
        }
        st->idle.fetch_add(1);
        unsigned spins = 0;
        while (true) {
            if (st->offered.load() > 0) {
                if (auto c = popOffer()) {
                    st->idle.fetch_sub(1);
                    timed(*c, body, tally);
                    st->idle.fetch_add(1);
                    st->stopWorking();
                    spins = 0;
                    continue;
                }
            }
            // order matters: a range is offered only by a working thread, before it stops working
            if (st->working.load() == 0 && st->offered.load() == 0) {
                break;
            }
            if (spins < SplitState::spinLimit) {
                ++spins;
                SplitState::pause();
                continue;
            }
            // spun long enough: sleep until a range is offered or nobody works any more
            st->sleepUntil([&] { return !pool.empty() || st->working.load() == 0; });
        }
        st->idle.fetch_sub(1);
        tally.publish();
    }

    /**
     * One step of a RuleGroup task: mode 0 takes whole chunks until none is left (the caller is
     * counted as working), mode 1 processes ranges offered in this loop until none is left, mode 2
     * runs the whole loop as a plain SplittingLoop (every thread of the team calls run()).
     */
    template <class Body>
    void step(int mode, Body&& body) {
        Tally tally(Timed && mode != 2 ? costSink : nullptr);    // mode 2: run() keeps its own tally
        if (mode == 0) {
            for (std::size_t i = next.fetch_add(1); i < part.size(); i = next.fetch_add(1)) {
                timed(Sub(part[i].begin(), part[i].end()), body, tally);
            }
        } else if (mode == 1) {
            while (auto c = popOffer()) {
                timed(*c, body, tally);
                st->stopWorking();
            }
        } else {
            run(body);
        }
        tally.publish();
    }

    /** Whether a range of this loop is on offer (RuleGroup helpers look here). */
    bool hasOffers() const {
        return pending.load(std::memory_order_relaxed) > 0;
    }

    /** Whether the loop is worth forking a team for (see parallelWorthIt). */
    bool worthForking() const {
        return parallelWorthIt(part);
    }

    /**
     * A loop of a RuleGroup that must not run in the group's region (decided at run time, before
     * the group runs): the group runs it on its own first, through fn(3), which opens its own
     * parallel region if it needs one.
     */
    void setAlone(bool a) {
        alone = a;
    }

    /** Whether the loop runs in the group's region. */
    bool joins() const {
        return !alone;
    }

    /** Runs the loop on its own; fn(2) is the per-thread body in a region of its own. */
    template <class Fn>
    void runAlone(Fn& fn) {
        if (alone) {
            if constexpr (Timed) {
                if (costSink != nullptr) {
                    // a parallel region of its own: its wall time, counted for the whole team
                    const std::uint64_t t0 = loopClockNs();
                    fn(3);
                    const std::uint64_t t = loopClockNs() - t0;
                    costSink->add(t, 1, t);
                    return;
                }
            }
            fn(3);
            return;
        }
#pragma omp parallel if (worthForking()) num_threads(roundTeam())
        { fn(2); }
    }

public:
    bool idleWaiting() const {
        return st->idle.load(std::memory_order_relaxed) > st->offered.load(std::memory_order_relaxed);
    }

    template <class O, class I>
    bool splitInner(const O& o, I& cur, I& end, std::size_t done, std::uint64_t& t0) {
        const std::uint64_t now = loopClockNs();
        if (t0 == 0) {
            t0 = now;    // the pace is measured from the first check on
            return true;
        }
        std::size_t left = 0;
        for (auto i = cur; i != end; ++i) {
            ++left;
        }
        if (left < 2 * innerSplitStride()) {
            return false;
        }
        const double perTuple = static_cast<double>(now - t0) / static_cast<double>(std::max<std::size_t>(done, 1));
        if (perTuple * static_cast<double>(left / 2) < minSplitSeconds * 1e9) {
            return true;    // maybe later, at a slower pace
        }
        auto mid = cur;
        for (std::size_t j = 0; j < left - left / 2; ++j) {
            ++mid;
        }
        Iter next = o;
        ++next;
        Sub piece(o, next);
        piece.inner = std::make_shared<std::pair<I, I>>(mid, end);
        offer(std::move(piece));
        end = mid;
        return true;
    }

    /** Inner tuples between two idle checks of an inner range (env SOUFFLE_PAR_INNER_SPLIT, 0 = off). */
    static std::size_t innerSplitStride() {
        static const std::size_t v = [] {
            const char* e = std::getenv("SOUFFLE_PAR_INNER_SPLIT");
            return e ? static_cast<std::size_t>(std::strtoull(e, nullptr, 10)) : std::size_t(64);
        }();
        return v;
    }

private:
    /** Takes an offered range; the caller then counts as working (under the mutex). */
    std::optional<Sub> popOffer() {
        std::lock_guard<std::mutex> lock(st->mutex);
        if (pool.empty()) {
            return std::nullopt;
        }
        Sub c = pool.back();
        pool.pop_back();
        st->working.fetch_add(1);
        pending.fetch_sub(1);
        st->offered.fetch_sub(1);
        return c;
    }

    /**
     * Range times of one thread's visit of the loop, published to the sink once at the end.
     * Trivially destructible on purpose (no clean-up code in every loop); an exception skips publish().
     */
    struct Tally {
        explicit Tally(LoopCost* sink) : sink(sink) {}
        Tally(const Tally&) = delete;
        Tally& operator=(const Tally&) = delete;
        void publish() {
            if (sink != nullptr && count > 0) {
                sink->add(sum, count, longest);
            }
        }
        void add(std::uint64_t t) {
            sum += t;
            ++count;
            longest = std::max(longest, t);
        }
        LoopCost* const sink;
        std::uint64_t sum = 0;
        std::uint64_t count = 0;
        std::uint64_t longest = 0;
    };

    /** process(), with the range timed when the loop is Timed and has a sink. */
    template <class Body>
    __attribute__((always_inline)) inline void timed(const Sub& chunk, Body& body, Tally& tally) {
        if constexpr (!Timed) {
            process(chunk, body);
        } else {
            const bool on = tally.sink != nullptr;
            const std::uint64_t t0 = on ? loopClockNs() : 0;
            process(chunk, body);
            if (on) {
                tally.add(loopClockNs() - t0);
            }
        }
    }

    template <class Body>
    void process(const Sub& chunk, Body& body) {
        if (block == 0) {
            Sub all(chunk.begin(), chunk.end());
            all.inner = chunk.inner;
            body(all);
            return;
        }
        using clock = std::chrono::steady_clock;
        const auto t0 = clock::now();
        std::size_t done = 0;    // tuples processed in this range
        std::size_t left = 0;    // tuples left in [cur, end), once counted (0: not counted)
        auto cur = chunk.begin();
        auto end = chunk.end();
        bool first = true;
        while (cur != end) {
            auto stop = cur;
            std::size_t k = 0;
            for (; k < block && stop != end; ++k) {
                ++stop;
            }
            Sub blk(cur, stop);
            blk.loop = this;
            if (first) {
                blk.inner = chunk.inner;
                first = false;
            }
            body(blk);
            cur = stop;
            done += k;
            if (left != 0) {
                left -= k;
            }
            // idle > 0 implies that all chunks are taken. `idle` is written only at the end of the
            // loop, so this check does not touch the cache line of `next`, which the chunk grabs
            // keep moving between cores.
            if (cur == end ||
                    st->idle.load(std::memory_order_relaxed) <= st->offered.load(std::memory_order_relaxed)) {
                continue;
            }
            if (left == 0) {
                for (auto i = cur; i != end; ++i) {
                    ++left;
                }
            }
            if (left < 2 * block) {
                continue;
            }
            // split only if the half handed over is worth a hand-over, at this range's pace so far
            const double elapsed = std::chrono::duration<double>(clock::now() - t0).count();
            if (elapsed / static_cast<double>(done) * static_cast<double>(left / 2) < minSplitSeconds) {
                continue;
            }
            auto mid = cur;
            for (std::size_t j = 0; j < left - left / 2; ++j) {
                ++mid;
            }
            offer(Sub(mid, end));
            end = mid;
            left -= left / 2;
        }
    }

    /** Puts a range into the pool and wakes a sleeping idle thread. */
    void offer(Sub&& c) {
        std::lock_guard<std::mutex> lock(st->mutex);
        pool.push_back(std::move(c));
        ++pool_pushes;
        pending.fetch_add(1);
        st->offered.fetch_add(1);
        if (st->sleepers.load() > 0) {
            st->wakeup.notify_one();
        }
    }

    /**
     * Smallest estimated work, in seconds, of a half that is handed to an idle thread. Below
     * that, waking a thread and moving the range costs more than it saves.
     */
    static constexpr double minSplitSeconds = 50e-6;

    const std::vector<Chunk>& part;
    const std::size_t block;
    bool alone = false;
    LoopCost* costSink = nullptr;
    SplitState own;
    SplitState* const st;
    alignas(hardware_destructive_interference_size) std::atomic<std::size_t> next{0};
    std::atomic<int> pending{0};
    std::vector<Sub> pool;
    std::size_t pool_pushes = 0;
};

/**
 * Whether rule groups run concurrently (env SOUFFLE_CONCURRENT_RULES, default on; 0 turns it
 * off, and each rule of a group then runs on its own as before).
 */
inline bool concurrentRulesOn() {
    static const bool v = [] {
        const char* e = std::getenv("SOUFFLE_CONCURRENT_RULES");
        return !(e != nullptr && e[0] == '0' && e[1] == '\0');
    }();
    return v;
}

/** A task of a RuleGroup that runs a query without a parallel loop, on the first thread to reach it. */
class SerialTask {
public:
    /** Whether the calling thread runs the query in this step (see SplittingLoop::step). */
    bool take(int mode) {
        if (mode == 2) {
            return true;
        }
        return mode == 0 && !taken.exchange(true, std::memory_order_relaxed);
    }
    bool hasOffers() const {
        return false;
    }
    bool worthForking() const {
        return false;
    }
    bool joins() const {
        return true;
    }
    template <class Fn>
    void runAlone(Fn& fn) {
        fn(2);
    }

private:
    std::atomic<bool> taken{false};
};

/** A task of a RuleGroup: a SplittingLoop or SerialTask, and its per-thread body fn(mode). */
template <class Obj, class Fn>
struct GroupTask {
    Obj& obj;
    Fn& fn;
};

template <class Obj, class Fn>
GroupTask<Obj, Fn> groupTask(Obj& obj, Fn& fn) {
    return {obj, fn};
}

/**
 * Thread-local tick counter for the per-member cost of RuleGroups: the time stamp counter on
 * x86 (constant rate, synchronised across cores on current CPUs; a few ns per read), else the
 * monotonic clock in ns. Only ratios of ticks within one group run are used.
 */
inline std::uint64_t groupTicks() {
#if defined(__x86_64__) || defined(__i386__)
    return __builtin_ia32_rdtsc();
#else
    return static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

/** Threads of a parallel region opened now (the factor for a task that runs alone). */
inline std::uint64_t groupTeamSize() {
#ifdef _OPENMP
    return static_cast<std::uint64_t>(roundTeam());
#else
    return 1;
#endif
}

/**
 * Rules of one round that run concurrently in one parallel region (docs/parallel-eval.md).
 *
 * The synthesiser puts rules into a group only if none of them reads a relation that another
 * one writes, so any interleaving gives the result of running them one after another. Every
 * thread of the team takes chunks of the first rule's loop, moves on to the next rule as soon
 * as no chunk is left, and so on through the group; there is no barrier between rules. A
 * thread that is through all rules is idle: it helps with ranges that working threads split
 * off and offer (SplittingLoop), in any rule, and leaves when nobody works and nothing is
 * offered. The team is the program's one team of threads, and rule bodies contain no parallel
 * constructs, so there is no nested parallelism: the query buffers of serial rules are declared
 * before the group and flushed after its region (a bulk flush needs its relation to itself).
 *
 * Timed = N > 0 (live run data, N = number of tasks): the group measures the thread time of
 * each task in ticks (groupTicks): one tick read per task visit of a thread, summed in locals
 * and added to cost(k) once per thread and task at the end of the region. A task that runs
 * alone (its own region, or concurrent rules off) is charged its wall time times the team size.
 * Spinning and sleeping between tasks is charged to no task. Timed = 0 (RuleGroup) compiles
 * with no timing code at all.
 */
template <std::size_t Timed = 0>
class BasicRuleGroup {
public:
    SplitState& state() {
        return st;
    }

    /** Ticks of thread time task k of the last run() took (Timed > 0 only). */
    std::uint64_t cost(std::size_t k) const {
        return costs[k].load(std::memory_order_relaxed);
    }

    /** Sum of cost(k) over all tasks. */
    std::uint64_t costTotal() const {
        std::uint64_t t = 0;
        for (std::size_t k = 0; k < Timed; k++) {
            t += cost(k);
        }
        return t;
    }

    template <class... Tasks>
    void run(Tasks&&... tasks) {
        static_assert(Timed == 0 || Timed == sizeof...(Tasks), "a timed RuleGroup needs one slot per task");
        if constexpr (Timed > 0) {
            for (auto& c : costs) {
                c.store(0, std::memory_order_relaxed);
            }
        }
        // The per-task steps are member templates of the single task type, called from folds over
        // the pack: lambdas inside run()/team() would be instantiated once per task with a symbol
        // name that spells out every task type of the group (quadratic symbol size, slow compile
        // and link of large groups).
        std::size_t k = 0;
        if (!concurrentRulesOn()) {
            (runTaskAlone(tasks, k++), ...);
            return;
        }
        // tasks that must run on their own go first; they conflict with no task of the group
        (aloneFirst(tasks, k++), ...);
        const bool fork = ((tasks.obj.joins() && tasks.obj.worthForking()) || ...);
#pragma omp parallel if (fork) num_threads(roundTeam())
        { team(tasks...); }
    }

private:
    /** Runs task k on its own (its own region if it needs one); Timed: wall time times the team size. */
    template <class Task>
    void runTaskAlone(Task& t, std::size_t k) {
        if constexpr (Timed > 0) {
            const std::uint64_t t0 = ticks();
            t.obj.runAlone(t.fn);
            addCost(k, (ticks() - t0) * groupTeamSize());
        } else {
            (void)k;
            t.obj.runAlone(t.fn);
        }
    }

    template <class Task>
    void aloneFirst(Task& t, std::size_t k) {
        if (!t.obj.joins()) {
            runTaskAlone(t, k);
        }
    }

    /** First pass of a thread over task k: whole chunks (fn(0)). */
    template <class Task>
    void takeChunks(Task& t, std::size_t k, [[maybe_unused]] std::uint64_t* local,
            [[maybe_unused]] std::uint64_t& last) {
        if (t.obj.joins()) {
#ifdef SOUFFLE_LIVE_MEMBER_TRUTH
            // validation build: a full clock read around every task call, added at once
            if constexpr (Timed > 0) {
                const std::uint64_t t0 = truthNs();
                t.fn(0);
                addCost(k, truthNs() - t0);
            } else {
                t.fn(0);
            }
#else
            t.fn(0);
            if constexpr (Timed > 0) {
                const std::uint64_t now = groupTicks();
                local[k] += now - last;
                last = now;
            }
#endif
        }
        (void)k;
    }

    /** An idle thread helps task k if it has ranges on offer (fn(1)); returns whether it did. */
    template <class Task>
    bool helpTask(Task& t, std::size_t k, [[maybe_unused]] std::uint64_t* local) {
        if (!(t.obj.joins() && t.obj.hasOffers())) {
            return false;
        }
        st.idle.fetch_sub(1);
        if constexpr (Timed > 0) {
#ifdef SOUFFLE_LIVE_MEMBER_TRUTH
            const std::uint64_t t0 = truthNs();
            t.fn(1);
            addCost(k, truthNs() - t0);
#else
            const std::uint64_t t0 = groupTicks();
            t.fn(1);
            local[k] += groupTicks() - t0;
#endif
        } else {
            (void)k;
            t.fn(1);
        }
        st.idle.fetch_add(1);
        return true;
    }

    template <class... Tasks>
    void team(Tasks&... tasks) {
        // Timed: ticks per task of this thread (unused when not timed)
        std::uint64_t local[Timed > 0 ? Timed : 1] = {};
        std::uint64_t last = 0;
        if constexpr (Timed > 0) {
            last = groupTicks();
        }
        st.working.fetch_add(1);
        std::size_t k = 0;
        (takeChunks(tasks, k++, local, last), ...);
        st.stopWorking();
        st.idle.fetch_add(1);
        unsigned spins = 0;
        while (true) {
            if (st.offered.load() > 0) {
                bool any = false;
                std::size_t h = 0;
                ((any |= helpTask(tasks, h++, local)), ...);
                if (any) {
                    spins = 0;
                    continue;
                }
            }
            // a range is offered only by a working thread, before it stops working
            if (st.working.load() == 0 && st.offered.load() == 0) {
                break;
            }
            if (spins < SplitState::spinLimit) {
                ++spins;
                SplitState::pause();
                continue;
            }
            st.sleepUntil([&] { return st.offered.load() > 0 || st.working.load() == 0; });
        }
        st.idle.fetch_sub(1);
        if constexpr (Timed > 0) {
            publish(local);
        }
    }

    /** Adds one thread's task ticks to the shared slots: once per thread and task per run. */
    __attribute__((noinline)) void publish(const std::uint64_t* local) {
        for (std::size_t k = 0; k < Timed; k++) {
            if (local[k] != 0) {
                costs[k].fetch_add(local[k], std::memory_order_relaxed);
            }
        }
    }

#ifdef SOUFFLE_LIVE_MEMBER_TRUTH
    static std::uint64_t truthNs() {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                                                  .count());
    }
#endif

    /** Ticks for tasks that run alone (the validation build: ns, as its in-region times). */
    static std::uint64_t ticks() {
#ifdef SOUFFLE_LIVE_MEMBER_TRUTH
        return truthNs();
#else
        return groupTicks();
#endif
    }

    void addCost(std::size_t k, std::uint64_t t) {
        costs[k].fetch_add(t, std::memory_order_relaxed);
    }

    SplitState st;
    std::atomic<std::uint64_t> costs[Timed > 0 ? Timed : 1] = {};
};

/** A RuleGroup without timing. */
using RuleGroup = BasicRuleGroup<0>;
}  // namespace souffle

namespace souffle {

struct SeqConcurrentLanes {
    struct TrivialLock {
        ~TrivialLock() {}
    };

    using lane_id = std::size_t;
    using unique_lock_type = TrivialLock;

    explicit SeqConcurrentLanes(std::size_t = 1) {}
    SeqConcurrentLanes(const SeqConcurrentLanes&) = delete;
    SeqConcurrentLanes(SeqConcurrentLanes&&) = delete;

    virtual ~SeqConcurrentLanes() {}

    std::size_t lanes() const {
        return 1;
    }

    void setNumLanes(const std::size_t) {}

    unique_lock_type guard(const lane_id) const {
        return TrivialLock();
    }

    void lock(const lane_id) const {
        return;
    }

    void unlock(const lane_id) const {
        return;
    }

    void beforeLockAllBut(const lane_id) const {
        return;
    }

    void beforeUnlockAllBut(const lane_id) const {
        return;
    }

    void lockAllBut(const lane_id) const {
        return;
    }

    void unlockAllBut(const lane_id) const {
        return;
    }
};

#ifdef IS_PARALLEL

/**
 * A small utility class for implementing simple locks.
 */
class Lock {
    // the underlying mutex
    std::mutex mux;

public:
    struct Lease {
        Lease(std::mutex& mux) : mux(&mux) {
            mux.lock();
        }
        Lease(Lease&& other) : mux(other.mux) {
            other.mux = nullptr;
        }
        Lease(const Lease& other) = delete;
        ~Lease() {
            if (mux != nullptr) {
                mux->unlock();
            }
        }

    protected:
        std::mutex* mux;
    };

    // acquired the lock for the live-cycle of the returned guard
    Lease acquire() {
        return Lease(mux);
    }

    void lock() {
        mux.lock();
    }

    bool try_lock() {
        return mux.try_lock();
    }

    void unlock() {
        mux.unlock();
    }
};

//    /* valuable source: http://locklessinc.com/articles/locks/ */

namespace detail {

/* Pause instruction to prevent excess processor bus usage */
#if defined _MSC_VER
#define cpu_relax() YieldProcessor()
#else
#ifdef __x86_64__
#define cpu_relax() asm volatile("pause\n" : : : "memory")
#else
#define cpu_relax() asm volatile("" : : : "memory")
#endif
#endif

/**
 * A utility class managing waiting operations for spin locks.
 */
class Waiter {
    int i = 0;

public:
    Waiter() = default;

    /**
     * Conducts a wait operation.
     */
    void operator()() {
        ++i;
        if ((i % 1000) == 0) {
            // there was no progress => let others work
            pthread_yield();
        } else {
            // relax this CPU
            cpu_relax();
        }
    }
};
}  // namespace detail

/* compare: http://en.cppreference.com/w/cpp/atomic/atomic_flag */
class SpinLock {
    std::atomic<int> lck{0};

public:
    SpinLock() = default;

    void lock() {
        detail::Waiter wait;
        while (!try_lock()) {
            wait();
        }
    }

    bool try_lock() {
        int should = 0;
        return lck.compare_exchange_weak(should, 1, std::memory_order_acquire);
    }

    void unlock() {
        lck.store(0, std::memory_order_release);
    }
};

/**
 * A read/write lock for increased access performance on a
 * read-heavy use case.
 */
class ReadWriteLock {
    /**
     * Based on paper:
     *         Scalable Reader-Writer Synchronization
     *         for Shared-Memory Multiprocessors
     *
     * Layout of the lock:
     *      31        ...             2                    1                    0
     *      +-------------------------+--------------------+--------------------+
     *      | interested reader count |   waiting writer   | active writer flag |
     *      +-------------------------+--------------------+--------------------+
     */

    std::atomic<int> lck{0};

public:
    ReadWriteLock() = default;

    void start_read() {
        // add reader
        auto r = lck.fetch_add(4, std::memory_order_acquire);

        // wait until there is no writer any more
        detail::Waiter wait;
        while (r & 0x3) {
            // release reader
            end_read();

            // wait a bit
            wait();

            // apply as a reader again
            r = lck.fetch_add(4, std::memory_order_acquire);

        }  // while there is a writer => spin
    }

    void end_read() {
        lck.fetch_sub(4, std::memory_order_release);
    }

    void start_write() {
        detail::Waiter wait;

        // set wait-for-write bit
        auto stat = lck.fetch_or(2, std::memory_order_acquire);
        while (stat & 0x2) {
            wait();
            stat = lck.fetch_or(2, std::memory_order_acquire);
        }

        // the caller may starve here ...
        int should = 2;
        while (!lck.compare_exchange_strong(
                should, 1, std::memory_order_acquire, std::memory_order_relaxed)) {
            wait();
            should = 2;
        }
    }

    bool try_write() {
        int should = 0;
        return lck.compare_exchange_strong(should, 1, std::memory_order_acquire, std::memory_order_relaxed);
    }

    void end_write() {
        lck.fetch_sub(1, std::memory_order_release);
    }

    bool try_upgrade_to_write() {
        int should = 4;
        return lck.compare_exchange_strong(should, 1, std::memory_order_acquire, std::memory_order_relaxed);
    }

    void downgrade_to_read() {
        // delete write bit + set num readers to 1
        lck.fetch_add(3, std::memory_order_release);
    }
};

/**
 * An implementation of an optimistic r/w lock.
 */
class OptimisticReadWriteLock {
    /**
     * The version number utilized for the synchronization.
     *
     * Usage:
     *      - even version numbers are stable versions, not being updated
     *      - odd version numbers are temporary versions, currently being updated
     */
    std::atomic<int> version{0};

public:
    /**
     * The lease utilized to link start and end of read phases.
     */
    class Lease {
        friend class OptimisticReadWriteLock;
        int version;

    public:
        Lease(int version = 0) : version(version) {}
        Lease(const Lease& lease) = default;
        Lease& operator=(const Lease& other) = default;
        Lease& operator=(Lease&& other) = default;
    };

    /**
     * A default constructor initializing the lock.
     */
    OptimisticReadWriteLock() = default;

    /**
     * Starts a read phase, making sure that there is currently no
     * active concurrent modification going on. The resulting lease
     * enables the invoking process to later-on verify that no
     * concurrent modifications took place.
     */
    Lease start_read() {
        detail::Waiter wait;

        // get a snapshot of the lease version
        auto v = version.load(std::memory_order_acquire);

        // spin while there is a write in progress
        while ((v & 0x1) == 1) {
            // wait for a moment
            wait();
            // get an updated version
            v = version.load(std::memory_order_acquire);
        }

        // done
        return Lease(v);
    }

    /**
     * Tests whether there have been concurrent modifications since
     * the given lease has been issued.
     *
     * @return true if no updates have been conducted, false otherwise
     */
    bool validate(const Lease& lease) {
        // check whether version number has changed in the mean-while
        std::atomic_thread_fence(std::memory_order_acquire);
        return lease.version == version.load(std::memory_order_relaxed);
    }

    /**
     * Ends a read phase by validating the given lease.
     *
     * @return true if no updates have been conducted since the
     *         issuing of the lease, false otherwise
     */
    bool end_read(const Lease& lease) {
        // check lease in the end
        return validate(lease);
    }

    /**
     * Starts a write phase on this lock be ensuring exclusive access
     * and invalidating any existing read lease.
     */
    void start_write() {
        detail::Waiter wait;

        // set last bit => make it odd
        auto v = version.fetch_or(0x1, std::memory_order_acquire);

        // check for concurrent writes
        while ((v & 0x1) == 1) {
            // wait for a moment
            wait();
            // get an updated version
            v = version.fetch_or(0x1, std::memory_order_acquire);
        }

        // done
    }

    /**
     * Tries to start a write phase unless there is a currently ongoing
     * write operation. In this case no write permission will be obtained.
     *
     * @return true if write permission has been granted, false otherwise.
     */
    bool try_start_write() {
        auto v = version.fetch_or(0x1, std::memory_order_acquire);
        return !(v & 0x1);
    }

    /**
     * Updates a read-lease to a write permission by a) validating that the
     * given lease is still valid and b) making sure that there is no currently
     * ongoing write operation.
     *
     * @return true if the lease was still valid and write permissions could
     *      be granted, false otherwise.
     */
    bool try_upgrade_to_write(const Lease& lease) {
        auto v = version.fetch_or(0x1, std::memory_order_acquire);

        // check whether write privileges have been gained
        if (v & 0x1) return false;  // there is another writer already

        // check whether there was no write since the gain of the read lock
        if (lease.version == v) return true;

        // if there was, undo write update
        abort_write();

        // operation failed
        return false;
    }

    /**
     * Aborts a write operation by reverting to the version number before
     * starting the ongoing write, thereby re-validating existing leases.
     */
    void abort_write() {
        // reset version number
        version.fetch_sub(1, std::memory_order_release);
    }

    /**
     * Ends a write operation by giving up the associated exclusive access
     * to the protected data and abandoning the provided write permission.
     */
    void end_write() {
        // update version number another time
        version.fetch_add(1, std::memory_order_release);
    }

    /**
     * Tests whether currently write permissions have been granted to any
     * client by this lock.
     *
     * @return true if so, false otherwise
     */
    bool is_write_locked() const {
        return version & 0x1;
    }
};

/**
 * Lane of the calling thread if it is an IO worker thread, otherwise -1.
 * IOPool workers set it so that their symbol and record table accesses do not
 * share the lanes of the OpenMP evaluation threads.
 */
inline std::ptrdiff_t& ioThreadLane() {
    static thread_local std::ptrdiff_t lane = -1;
    return lane;
}

/** Concurrent lanes locking mechanism. */
struct MutexConcurrentLanes {
    using lane_id = std::size_t;
    using unique_lock_type = std::unique_lock<std::mutex>;

    explicit MutexConcurrentLanes(const std::size_t Sz) : Size(Sz), Attribution(attribution(Sz)) {
        Lanes = std::make_unique<Lane[]>(Sz);
    }
    MutexConcurrentLanes(const MutexConcurrentLanes&) = delete;
    MutexConcurrentLanes(MutexConcurrentLanes&&) = delete;

    virtual ~MutexConcurrentLanes() {}

    // Return the number of lanes.
    std::size_t lanes() const {
        return Size;
    }

    // Select a lane
    lane_id getLane(std::size_t I) const {
        if (Attribution == lane_attribution::mod_power_of_2) {
            return I & (Size - 1);
        } else {
            return I % Size;
        }
    }

    /** Change the number of lanes.
     * DO not use while threads are using this object.
     */
    void setNumLanes(const std::size_t NumLanes) {
        Size = (NumLanes == 0 ? 1 : NumLanes);
        Attribution = attribution(Size);
        Lanes = std::make_unique<Lane[]>(Size);
    }

    unique_lock_type guard(const lane_id Lane) const {
        return unique_lock_type(Lanes[Lane].Access);
    }

    // Lock the given lane.
    // Must eventually be followed by unlock(Lane).
    void lock(const lane_id Lane) const {
        Lanes[Lane].Access.lock();
    }

    // Unlock the given lane.
    // Must already be the owner of the lane's lock.
    void unlock(const lane_id Lane) const {
        Lanes[Lane].Access.unlock();
    }

    // Acquire the capability to lock all other lanes than the given one.
    //
    // Must eventually be followed by beforeUnlockAllBut(Lane).
    void beforeLockAllBut(const lane_id Lane) const {
        if (!BeforeLockAll.try_lock()) {
            // If we cannot get the lock immediately, it means it was acquired
            // concurrently by another lane that will also try to acquire our
            // lane lock.
            // So we release our lane lock to let the concurrent operation
            // progress.
            unlock(Lane);
            BeforeLockAll.lock();
            lock(Lane);
        }
    }

    // Release the capability to lock all other lanes than the given one.
    //
    // Must already be the owner of that capability.
    void beforeUnlockAllBut(const lane_id) const {
        BeforeLockAll.unlock();
    }

    // Lock all lanes but the given one.
    //
    // Must already have acquired the capability to lock all other lanes
    // by calling beforeLockAllBut(Lane).
    //
    // Must eventually be followed by unlockAllBut(Lane).
    void lockAllBut(const lane_id Lane) const {
        for (std::size_t I = 0; I < Size; ++I) {
            if (I != Lane) {
                Lanes[I].Access.lock();
            }
        }
    }

    // Unlock all lanes but the given one.
    // Must already be the owner of all the lanes' locks.
    void unlockAllBut(const lane_id Lane) const {
        for (std::size_t I = 0; I < Size; ++I) {
            if (I != Lane) {
                Lanes[I].Access.unlock();
            }
        }
    }

private:
    enum lane_attribution { mod_power_of_2, mod_other };

    struct Lane {
        alignas(hardware_destructive_interference_size) std::mutex Access;
    };

    static constexpr lane_attribution attribution(const std::size_t Sz) {
        assert(Sz > 0);
        if ((Sz & (Sz - 1)) == 0) {
            // Sz is a power of 2
            return lane_attribution::mod_power_of_2;
        } else {
            return lane_attribution::mod_other;
        }
    }

protected:
    std::size_t Size;
    lane_attribution Attribution;

private:
    mutable std::unique_ptr<Lane[]> Lanes;

    alignas(hardware_destructive_interference_size) mutable std::mutex BeforeLockAll;
};

class ConcurrentLanes : public MutexConcurrentLanes {
    using Base = MutexConcurrentLanes;

public:
    using lane_id = Base::lane_id;
    using Base::beforeLockAllBut;
    using Base::beforeUnlockAllBut;
    using Base::guard;
    using Base::lock;
    using Base::lockAllBut;
    using Base::unlock;
    using Base::unlockAllBut;

    explicit ConcurrentLanes(const std::size_t Sz) : MutexConcurrentLanes(Sz) {}
    ConcurrentLanes(const ConcurrentLanes&) = delete;
    ConcurrentLanes(ConcurrentLanes&&) = delete;

    lane_id threadLane() const {
        // IO worker threads (see souffle/io/IOPool.h) are not OpenMP threads; they get
        // their own lanes, placed after the lanes of the evaluation threads.
        const std::ptrdiff_t ioLane = ioThreadLane();
        if (ioLane >= 0) {
            return getLane(static_cast<std::size_t>(ioLane));
        }
        return getLane(static_cast<std::size_t>(omp_get_thread_num()));
    }

    void setNumLanes(const std::size_t NumLanes) {
        Base::setNumLanes(NumLanes == 0 ? omp_get_max_threads() : NumLanes);
    }

    unique_lock_type guard() const {
        return Base::guard(threadLane());
    }

    void lock() const {
        return Base::lock(threadLane());
    }

    void unlock() const {
        return Base::unlock(threadLane());
    }

    void beforeLockAllBut() const {
        return Base::beforeLockAllBut(threadLane());
    }

    void beforeUnlockAllBut() const {
        return Base::beforeUnlockAllBut(threadLane());
    }

    void lockAllBut() const {
        return Base::lockAllBut(threadLane());
    }

    void unlockAllBut() const {
        return Base::unlockAllBut(threadLane());
    }
};

#else

/**
 * A small utility class for implementing simple locks.
 */
struct Lock {
    class Lease {};

    // no locking if there is no parallel execution
    Lease acquire() {
        return Lease();
    }

    void lock() {}

    bool try_lock() {
        return true;
    }

    void unlock() {}
};

/**
 * A 'sequential' non-locking implementation for a spin lock.
 */
class SpinLock {
public:
    SpinLock() = default;

    void lock() {}

    bool try_lock() {
        return true;
    }

    void unlock() {}
};

class ReadWriteLock {
public:
    ReadWriteLock() = default;

    void start_read() {}

    void end_read() {}

    void start_write() {}

    bool try_write() {
        return true;
    }

    void end_write() {}

    bool try_upgrade_to_write() {
        return true;
    }

    void downgrade_to_read() {}
};

/**
 * A 'sequential' non-locking implementation for an optimistic r/w lock.
 */
class OptimisticReadWriteLock {
public:
    class Lease {};

    OptimisticReadWriteLock() = default;

    Lease start_read() {
        return Lease();
    }

    bool validate(const Lease& /*lease*/) {
        return true;
    }

    bool end_read(const Lease& /*lease*/) {
        return true;
    }

    void start_write() {}

    bool try_start_write() {
        return true;
    }

    bool try_upgrade_to_write(const Lease& /*lease*/) {
        return true;
    }

    void abort_write() {}

    void end_write() {}

    bool is_write_locked() const {
        return true;
    }
};

struct ConcurrentLanes : protected SeqConcurrentLanes {
    using Base = SeqConcurrentLanes;
    using lane_id = SeqConcurrentLanes::lane_id;
    using unique_lock_type = SeqConcurrentLanes::unique_lock_type;

    using Base::lanes;
    using Base::setNumLanes;

    explicit ConcurrentLanes(std::size_t Sz = MAX_THREADS) : Base(Sz) {}
    ConcurrentLanes(const ConcurrentLanes&) = delete;
    ConcurrentLanes(ConcurrentLanes&&) = delete;

    virtual ~ConcurrentLanes() {}

    lane_id threadLane() const {
        return 0;
    }

    unique_lock_type guard() const {
        return Base::guard(threadLane());
    }

    void lock() const {
        return Base::lock(threadLane());
    }

    void unlock() const {
        return Base::unlock(threadLane());
    }

    void beforeLockAllBut() const {
        return Base::beforeLockAllBut(threadLane());
    }

    void beforeUnlockAllBut() const {
        return Base::beforeUnlockAllBut(threadLane());
    }

    void lockAllBut() const {
        return Base::lockAllBut(threadLane());
    }

    void unlockAllBut() const {
        return Base::unlockAllBut(threadLane());
    }
};

#endif

/**
 * Obtains a reference to the lock synchronizing output operations.
 */
inline Lock& getOutputLock() {
    static Lock outputLock;
    return outputLock;
}

}  // namespace souffle
