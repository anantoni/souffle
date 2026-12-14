/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file DupFilter.h
 *
 * Cheaper handling of duplicate derivations in compiled programs. Each part has its own
 * run-time switch (environment variable, read once) so that it can be measured alone:
 *
 *   SOUFFLE_DUP_MSET=N    membership set: an exact hash set of every tuple of a direct
 *                         B-tree relation, answering contains() with about one cache miss
 *                         instead of a B-tree walk. A relation gets one when its contains()
 *                         is called often (per-thread counter in the operation context) and
 *                         it holds at least N tuples at the next bulk merge into it; the set
 *                         is then kept in step by the bulk merges (souffle::bulk::merge adds
 *                         the merged source). Any other write (insert(), flush) makes it
 *                         stale until the next bulk merge rebuilds it. 0 = off (default).
 *   SOUFFLE_DUP_MSET_ADAPT=0|1 per-context choice between set and B-tree (default 1, see msetAdapt()).
 *   SOUFFLE_DUP_MSET_WANT=C    with ADAPT=0: B-tree lookups in one context that ask for a set (4096).
 *   SOUFFLE_DUP_RECENT=B  recent-push filter: per thread, a direct-mapped table of the last
 *                         2^B tuples pushed into an insert buffer; a push equal to the tuple
 *                         in its slot is dropped (it is already in the buffer). The table is
 *                         emptied (epoch bump) at every flush. Default 12 (4096 slots);
 *                         0 = off. On by default: it cut compute by 2-6% and peak RSS by up
 *                         to 21% on large points-to benchmarks, neutral (noise) elsewhere.
 *                         Adaptive per lane: after every window of 4096 pushes that dropped
 *                         under 1/32 of them, the lane skips the table for a back-off
 *                         number of pushes (65536, doubling up to 2^22 while the probes keep
 *                         failing), then probes again. A lane that drops little no longer
 *                         pays the hash and the table access on every push.
 *   SOUFFLE_DUP_LANE=1    sort and de-duplicate each thread's insert buffer before the
 *                         partitioned insert. 0 = off (default).
 *   SOUFFLE_DUP_STATS=1   print counters to stderr at exit.
 *
 * None of these changes the result: the membership set is exact (never a false answer)
 * and the recent filter drops only exact repeats of a tuple still in the same buffer.
 *
 ***********************************************************************/

#pragma once

#include "souffle/utility/RoundTeam.h"

#include "souffle/utility/ParallelUtil.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef _OPENMP
#include <omp.h>
#endif

namespace souffle {
namespace dup {

namespace detail {
inline long envLong(const char* name, long dflt) {
    const char* e = std::getenv(name);
    if (e == nullptr || *e == '\0') {
        return dflt;
    }
    return std::strtol(e, nullptr, 10);
}

/** Counters for SOUFFLE_DUP_STATS. */
struct Stats {
    std::atomic<std::uint64_t> msetBuilds{0};
    std::atomic<std::uint64_t> msetBuildTuples{0};
    std::atomic<std::uint64_t> msetAdds{0};
    std::atomic<std::uint64_t> msetBytes{0};
    std::atomic<std::uint64_t> msetPeakBytes{0};
    std::atomic<std::uint64_t> msetBuildNs{0};
    std::atomic<std::uint64_t> msetAddNs{0};
    std::atomic<std::uint64_t> recentPushes{0};
    std::atomic<std::uint64_t> recentDrops{0};
    std::atomic<std::uint64_t> laneIn{0};
    std::atomic<std::uint64_t> laneOut{0};

    void addBytes(std::int64_t d) {
        const auto now = static_cast<std::uint64_t>(
                static_cast<std::int64_t>(msetBytes.fetch_add(static_cast<std::uint64_t>(d))) + d);
        auto peak = msetPeakBytes.load();
        while (now > peak && !msetPeakBytes.compare_exchange_weak(peak, now)) {
        }
    }
};

inline void printStats();

inline Stats& stats() {
    static Stats* s = [] {
        auto* p = new Stats();
        if (envLong("SOUFFLE_DUP_STATS", 0) != 0) {
            std::atexit(printStats);
        }
        return p;
    }();
    return *s;
}

inline void printStats() {
    auto& s = stats();
    std::fprintf(stderr,
            "dup-stats: mset-builds=%llu mset-build-tuples=%llu mset-adds=%llu mset-bytes=%llu "
            "mset-peak-bytes=%llu mset-build-s=%.3f mset-add-s=%.3f recent-pushes=%llu recent-drops=%llu "
            "lane-in=%llu lane-out=%llu\n",
            (unsigned long long)s.msetBuilds.load(), (unsigned long long)s.msetBuildTuples.load(),
            (unsigned long long)s.msetAdds.load(), (unsigned long long)s.msetBytes.load(),
            (unsigned long long)s.msetPeakBytes.load(), s.msetBuildNs.load() * 1e-9,
            s.msetAddNs.load() * 1e-9, (unsigned long long)s.recentPushes.load(),
            (unsigned long long)s.recentDrops.load(), (unsigned long long)s.laneIn.load(),
            (unsigned long long)s.laneOut.load());
}

inline std::uint64_t nowNs() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
}

inline std::uint64_t mix64(std::uint64_t x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return x;
}
}  // namespace detail

/** Minimum relation size for a membership set (SOUFFLE_DUP_MSET), 0 = off. */
inline std::size_t msetMin() {
    static const std::size_t v = static_cast<std::size_t>(std::max(0L, detail::envLong("SOUFFLE_DUP_MSET", 0)));
    return v;
}

/**
 * Membership set lookup mode (SOUFFLE_DUP_MSET_ADAPT): 0 = every contains() of a relation with a
 * set goes to the set, and a relation asks for a set after SOUFFLE_DUP_MSET_WANT B-tree lookups in
 * one context. 1 = per operation context, in windows of 512 lookups: a context whose lookups mostly
 * hit the B-tree leaf of its previous lookup (keys in order) keeps using the B-tree; one whose
 * lookups mostly miss it uses the set (and only such contexts ask for a set); every 16th window of
 * a set-using context re-measures on the B-tree.
 */
inline bool msetAdapt() {
    static const bool v = detail::envLong("SOUFFLE_DUP_MSET_ADAPT", 1) != 0;
    return v;
}

/** Per operation context state of the membership set lookups. */
struct Probe {
    std::uint32_t calls = 0;
    std::uint32_t hits = 0;
    std::uint32_t setWindows = 0;
    bool tree = true;
};

/** contains() calls in one operation context that ask for a set (SOUFFLE_DUP_MSET_WANT, default 4096). */
inline std::uint32_t msetWantCalls() {
    static const std::uint32_t v = static_cast<std::uint32_t>(std::max(1L, detail::envLong("SOUFFLE_DUP_MSET_WANT", 4096)));
    return v;
}

/** log2 of the recent-push filter slots (SOUFFLE_DUP_RECENT, default 12), 0 = off. */
inline unsigned recentBits() {
    static const unsigned v = static_cast<unsigned>(std::min(24L, std::max(0L, detail::envLong("SOUFFLE_DUP_RECENT", 12))));
    return v;
}

/** De-duplicate insert buffers per thread before the partitioned insert (SOUFFLE_DUP_LANE). */
inline bool laneDedup() {
    static const bool v = detail::envLong("SOUFFLE_DUP_LANE", 0) != 0;
    return v;
}

inline bool statsOn() {
    static const bool v = detail::envLong("SOUFFLE_DUP_STATS", 0) != 0;
    return v;
}

/**
 * Hash of a tuple of 32-bit (or 64-bit) values. Always inlined: in a big generated stratum the
 * compiler stopped inlining it (cvc5: 6-value tuple hash outlined, +6.6% instructions, +2-3% time).
 */
template <class Tuple>
__attribute__((always_inline)) inline std::uint64_t hashTuple(const Tuple& t) {
    constexpr std::size_t N = std::tuple_size<Tuple>::value;
    std::uint64_t h = 0x9E3779B97F4A7C15ULL ^ N;
    std::size_t i = 0;
    if constexpr (sizeof(t[0]) == 4) {
        for (; i + 1 < N; i += 2) {
            const std::uint64_t w = static_cast<std::uint64_t>(static_cast<std::uint32_t>(t[i])) |
                                    (static_cast<std::uint64_t>(static_cast<std::uint32_t>(t[i + 1])) << 32);
            h = detail::mix64(h ^ w) + 0x9E3779B97F4A7C15ULL;
        }
    }
    for (; i < N; i++) {
        h = detail::mix64(h ^ static_cast<std::uint64_t>(t[i])) + 0x9E3779B97F4A7C15ULL;
    }
    return detail::mix64(h);
}

/**
 * The per-thread recent-push table of one insert buffer lane: direct mapped, 2^bits slots,
 * each a tuple and the epoch in which it was written. A slot of an older epoch is empty.
 */
template <class Tuple>
class RecentTable {
public:
    /** True if t was pushed into this lane since the last flush (and is still in its slot). */
    bool seen(const Tuple& t, unsigned bits) {
        if (offLeft != 0) {
            // backed off: this lane drops too little to pay for the table
            offLeft--;
            return false;
        }
        if (winPushes == ProbeWindow) {
            // end of a probe window: back off if under 1/32 of its pushes were dropped
            if (winDrops * 32 < winPushes) {
                offLeft = backoff;
                backoff = std::min<std::uint64_t>(backoff * 2, MaxBackoff);
            } else {
                backoff = FirstBackoff;
            }
            winPushes = winDrops = 0;
            if (offLeft != 0) {
                offLeft--;
                return false;
            }
        }
        winPushes++;
        if (!slots) {
            mask = (std::size_t(1) << bits) - 1;
            slots.reset(new Slot[mask + 1]);
            for (std::size_t i = 0; i <= mask; i++) {
                slots[i].ep = 0;
            }
        }
        pushes++;
        Slot& s = slots[hashTuple(t) & mask];
        if (s.ep == epoch && s.t == t) {
            drops++;
            winDrops++;
            return true;
        }
        s.t = t;
        s.ep = epoch;
        return false;
    }

    /** True if t is in its slot (pushed since the last flush); does not record t. */
    bool has(const Tuple& t) const {
        if (!slots) {
            return false;
        }
        const Slot& s = slots[hashTuple(t) & mask];
        return s.ep == epoch && s.t == t;
    }

    struct Slot {
        Tuple t;
        std::uint32_t ep;
    };
    /** The slot of t (allocates the table on first use); for a lookup followed by a store (one hash). */
    Slot* slotOf(const Tuple& t, unsigned bits) {
        if (!slots) {
            mask = (std::size_t(1) << bits) - 1;
            slots.reset(new Slot[mask + 1]);
            for (std::size_t i = 0; i <= mask; i++) {
                slots[i].ep = 0;
            }
        }
        return &slots[hashTuple(t) & mask];
    }

    /** True if slot s (from slotOf(t)) holds t. */
    bool holds(const Slot* s, const Tuple& t) const {
        return s->ep == epoch && s->t == t;
    }

    /** Record t in its slot s (from slotOf(t)). */
    void store(Slot* s, const Tuple& t) {
        s->t = t;
        s->ep = epoch;
    }

    /** Record t (its slot forgets the tuple it held). */
    void put(const Tuple& t, unsigned bits) {
        if (!slots) {
            mask = (std::size_t(1) << bits) - 1;
            slots.reset(new Slot[mask + 1]);
            for (std::size_t i = 0; i <= mask; i++) {
                slots[i].ep = 0;
            }
        }
        Slot& s = slots[hashTuple(t) & mask];
        s.t = t;
        s.ep = epoch;
    }

    /** Forget all tuples (called when the lane is flushed). */
    void reset() {
        epoch++;
        if (epoch == 0) {
            // wrapped: clear for real
            for (std::size_t i = 0; slots && i <= mask; i++) {
                slots[i].ep = 0;
            }
            epoch = 1;
        }
        if (pushes != 0 && statsOn()) {
            detail::stats().recentPushes += pushes;
            detail::stats().recentDrops += drops;
        }
        pushes = drops = 0;
    }

private:
    std::unique_ptr<Slot[]> slots;
    std::size_t mask = 0;
    std::uint32_t epoch = 1;
    std::uint64_t pushes = 0;
    std::uint64_t drops = 0;

    // Adaptive use (see SOUFFLE_DUP_RECENT above). A slot keeps its epoch while the lane is
    // backed off, and the epoch still moves at every flush, so a later hit is still an exact
    // repeat of a tuple in the buffer.
    static constexpr std::uint64_t ProbeWindow = 4096;
    static constexpr std::uint64_t FirstBackoff = 65536;
    static constexpr std::uint64_t MaxBackoff = std::uint64_t(1) << 22;
    std::uint64_t winPushes = 0;
    std::uint64_t winDrops = 0;
    std::uint64_t offLeft = 0;
    std::uint64_t backoff = FirstBackoff;

public:
    /** Whether the lane currently skips the table (for tests). */
    bool backedOff() const {
        return offLeft != 0;
    }
};

/**
 * Exact hash set of every tuple of a relation, in 2^12 shards (open addressing, linear
 * probing). Reads are lock-free and must not run at the same time as writes; writes take a
 * per-shard lock, so build() and add() may insert from many threads.
 *
 * Life cycle (state): OFF -> (wanted, big enough at a bulk merge) -> VALID. A bulk merge into
 * the relation moves VALID -> MERGING and back to VALID after adding the merged source. Any
 * other write moves VALID -> STALE; the next bulk merge rebuilds. purge() -> OFF.
 */
template <class Tuple>
class MemberSet {
public:
    enum : int { OFF = 0, VALID = 1, MERGING = 2, STALE = 3 };
    static constexpr unsigned ShardBits = 12;
    static constexpr std::size_t Shards = std::size_t(1) << ShardBits;

    MemberSet() : on(msetMin() != 0), adapt(msetAdapt()), want(msetWantCalls()) {}
    MemberSet(const MemberSet&) = delete;
    MemberSet& operator=(const MemberSet&) = delete;
    ~MemberSet() {
        release();
    }

    /** The set answers contains(). */
    bool valid() const {
        return state.load(std::memory_order_relaxed) == VALID;
    }

    bool contains(const Tuple& t) const {
        if (t == emptyTuple()) {
            return hasEmptyTuple.load(std::memory_order_relaxed);
        }
        const std::uint64_t h = hashTuple(t);
        const Shard& s = shards[h >> (64 - ShardBits)];
        std::size_t i = static_cast<std::size_t>(h) & s.mask;
        while (true) {
            const Tuple& x = s.slots[i];
            if (x == t) {
                return true;
            }
            if (x == emptyTuple()) {
                return false;
            }
            i = (i + 1) & s.mask;
        }
    }

    /** contains() through the set or the B-tree (ind: the master index, hints of the context). */
    template <class Ind, class Hints>
    bool lookup(const Tuple& t, const Ind& ind, Hints& hints, Probe& p) const {
        if (!on) {
            return ind.contains(t, hints);
        }
        const bool isValid = valid();
        if (!adapt) {
            if (isValid) {
                return contains(t);
            }
            if (++p.calls == want && !wanted.load(std::memory_order_relaxed)) {
                wanted.store(true, std::memory_order_relaxed);
            }
            return ind.contains(t, hints);
        }
        constexpr std::uint32_t Window = 512;
        bool r;
        if (p.tree || !isValid) {
            const int h = ind.findInHint(t, hints);
            if (h >= 0) {
                p.hits++;
                r = h != 0;
            } else {
                r = ind.contains(t, hints);
            }
        } else {
            r = contains(t);
        }
        if (++p.calls == Window) {
            if (p.tree || !isValid) {
                const bool local = p.hits * 2 >= Window;
                if (!local && !isValid && !wanted.load(std::memory_order_relaxed)) {
                    wanted.store(true, std::memory_order_relaxed);
                }
                p.tree = local;
                p.setWindows = 0;
            } else if (++p.setWindows == 16) {
                p.tree = true;  // re-measure
            }
            p.calls = 0;
            p.hits = 0;
        }
        return r;
    }

    /** A write that is not a bulk merge. */
    void touch() {
        if (on && state.load(std::memory_order_relaxed) == VALID) {
            state.store(STALE, std::memory_order_relaxed);
        }
    }

    /** Start of a bulk merge into the relation. */
    void beginMerge() {
        if (on) {
            int v = VALID;
            if (!state.compare_exchange_strong(v, MERGING) && v == MERGING) {
                // nested or overlapping merges: give up incremental upkeep
                state.store(STALE);
            }
        }
    }

    /**
     * End of a bulk merge of src into rel (rel already holds src). Adds src, or builds the set
     * from rel if it is wanted and rel is big enough. Called outside of parallel regions.
     */
    template <class Rel, class Src>
    void endMerge(const Rel& rel, const Src& src) {
        if (!on) {
            return;
        }
        const int st = state.load();
        if (st == MERGING) {
            const auto t0 = detail::nowNs();
            const std::size_t n = addAll(src);
            state.store(VALID);
            if (statsOn()) {
                detail::stats().msetAdds += n;
                detail::stats().msetAddNs += detail::nowNs() - t0;
            }
            return;
        }
        if (st == STALE || (st == OFF && wanted.load() && rel.size() >= msetMin())) {
            build(rel);
        }
    }

    /** Drop the set (relation purged). */
    void clear() {
        if (on && state.load(std::memory_order_relaxed) != OFF) {
            release();
            state.store(OFF);
        }
        if (on) {
            wanted.store(false, std::memory_order_relaxed);
        }
    }

private:
    struct Shard {
        Tuple* slots = nullptr;  // empty slots hold emptyTuple()
        std::size_t mask = 0;
        std::size_t count = 0;
        std::atomic_flag lock = ATOMIC_FLAG_INIT;
    };

    /** The value marking an empty slot; a real tuple equal to it is kept in hasEmptyTuple. */
    static const Tuple& emptyTuple() {
        static const Tuple e = [] {
            Tuple x;
            for (std::size_t a = 0; a < std::tuple_size<Tuple>::value; a++) {
                x[a] = static_cast<std::remove_reference_t<decltype(x[0])>>(0x5bd1e995);
            }
            return x;
        }();
        return e;
    }

    static Tuple* allocSlots(std::size_t n) {
        auto* p = static_cast<Tuple*>(std::malloc(n * sizeof(Tuple)));
        std::fill(p, p + n, emptyTuple());
        return p;
    }

    std::size_t bytesOf(std::size_t cap) const {
        return cap * sizeof(Tuple);
    }

    void initShard(Shard& s, std::size_t cap) {
        s.slots = allocSlots(cap);
        s.mask = cap - 1;
        s.count = 0;
    }

    void release() {
        if (!shards) {
            return;
        }
        std::int64_t freed = 0;
        for (std::size_t i = 0; i < Shards; i++) {
            freed += static_cast<std::int64_t>(bytesOf(shards[i].mask + 1));
            std::free(shards[i].slots);
        }
        shards.reset();
        hasEmptyTuple.store(false);
        if (statsOn()) {
            detail::stats().addBytes(-freed);
        }
    }

    /** Insert under the shard lock; grows the shard at 3/4 load. */
    void insertLocked(const Tuple& t) {
        if (t == emptyTuple()) {
            hasEmptyTuple.store(true, std::memory_order_relaxed);
            return;
        }
        const std::uint64_t h = hashTuple(t);
        Shard& s = shards[h >> (64 - ShardBits)];
        while (s.lock.test_and_set(std::memory_order_acquire)) {
        }
        if ((s.count + 1) * 4 > (s.mask + 1) * 3) {
            grow(s);
        }
        std::size_t i = static_cast<std::size_t>(h) & s.mask;
        while (true) {
            if (s.slots[i] == t) {
                break;
            }
            if (s.slots[i] == emptyTuple()) {
                s.slots[i] = t;
                s.count++;
                break;
            }
            i = (i + 1) & s.mask;
        }
        s.lock.clear(std::memory_order_release);
    }

    void grow(Shard& s) {
        const std::size_t oldCap = s.mask + 1;
        const std::size_t cap = oldCap * 2;
        Tuple* slots = allocSlots(cap);
        const std::size_t mask = cap - 1;
        for (std::size_t j = 0; j < oldCap; j++) {
            if (s.slots[j] == emptyTuple()) {
                continue;
            }
            std::size_t i = static_cast<std::size_t>(hashTuple(s.slots[j])) & mask;
            while (!(slots[i] == emptyTuple())) {
                i = (i + 1) & mask;
            }
            slots[i] = s.slots[j];
        }
        std::free(s.slots);
        s.slots = slots;
        s.mask = mask;
        if (statsOn()) {
            detail::stats().addBytes(static_cast<std::int64_t>(bytesOf(cap) - bytesOf(oldCap)));
        }
    }

    /** f(0..n-1) on all threads: a parallel loop, or a task loop inside a parallel region. */
    template <class F>
    static void forEach(std::size_t n, F&& f) {
#ifdef _OPENMP
        if (omp_in_parallel()) {
#pragma omp taskloop default(shared) num_tasks(boundedTasks(n))
            for (std::size_t i = 0; i < n; i++) {
                f(i);
            }
            return;
        }
#pragma omp parallel for schedule(dynamic, 1) num_threads(roundTeam())
        for (std::size_t i = 0; i < n; i++) {
            f(i);
        }
#else
        for (std::size_t i = 0; i < n; i++) {
            f(i);
        }
#endif
    }

    /** Insert every tuple of r (parallel over its partition). Returns the tuples visited. */
    template <class R>
    std::size_t addAll(const R& r) {
        auto part = r.partition();
        std::atomic<std::size_t> n{0};
        forEach(part.size(), [&](std::size_t c) {
            std::size_t k = 0;
            for (const auto& x : part[c]) {
                Tuple t;
                for (std::size_t a = 0; a < std::tuple_size<Tuple>::value; a++) {
                    t[a] = x[a];
                }
                insertLocked(t);
                k++;
            }
            n += k;
        });
        return n.load();
    }

    template <class Rel>
    void build(const Rel& rel) {
        const auto t0 = detail::nowNs();
        release();
        const std::size_t n = rel.size();
        // initial shard capacity: room for 1.5x the current size at 3/4 load
        std::size_t per = (n * 2) / Shards + 8;
        std::size_t cap = 8;
        while (cap < per) {
            cap <<= 1;
        }
        shards.reset(new Shard[Shards]);
        forEach(Shards / 64, [&](std::size_t b) {
            for (std::size_t i = b * 64; i < (b + 1) * 64; i++) {
                initShard(shards[i], cap);
            }
        });
        if (statsOn()) {
            detail::stats().addBytes(static_cast<std::int64_t>(bytesOf(cap) * Shards));
        }
        addAll(rel);
        state.store(VALID);
        if (statsOn()) {
            detail::stats().msetBuilds++;
            detail::stats().msetBuildTuples += n;
            detail::stats().msetBuildNs += detail::nowNs() - t0;
        }
    }

    const bool on;
    const bool adapt;
    const std::uint32_t want;
    std::atomic<int> state{OFF};
    mutable std::atomic<bool> wanted{false};
    std::unique_ptr<Shard[]> shards;
    std::atomic<bool> hasEmptyTuple{false};
};

/** Hooks used by BulkInsert.h for relation types that carry a membership set. */
template <class Rel, class = void>
struct HasMemberSet : std::false_type {};
template <class Rel>
struct HasMemberSet<Rel, std::void_t<decltype(std::declval<Rel&>().dupSet)>> : std::true_type {};

template <class Rel>
inline void touch(Rel& rel) {
    if constexpr (HasMemberSet<Rel>::value) {
        rel.dupSet.touch();
    }
}

template <class Rel>
inline void beginMerge(Rel& rel) {
    if constexpr (HasMemberSet<Rel>::value) {
        rel.dupSet.beginMerge();
    }
}

template <class Rel, class Src>
inline void endMerge(Rel& rel, const Src& src) {
    if constexpr (HasMemberSet<Rel>::value) {
        rel.dupSet.endMerge(rel, src);
    }
}

}  // namespace dup
}  // namespace souffle
