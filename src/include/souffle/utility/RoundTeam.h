/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file RoundTeam.h
 *
 * Team size of the parallel regions of one round of a fixpoint loop.
 *
 * Every parallel region costs a fixed time to start and to end, and with many threads that time
 * grows with the thread count (with OMP_WAIT_POLICY=passive the threads sleep on one futex and
 * the kernel serialises their wake-ups and waits). A round whose rules do little work is then
 * dominated by this cost: at 64 threads a round of a few ms takes about twice as long as at 16.
 *
 * The generated fixpoint loop reports the end of every round (roundEnd()). A round that took
 * less than the shrink time with the full team is followed by rounds with a smaller team
 * (smallTeam() threads); a round with the small team that took the grow time or more is
 * followed by rounds with the full team again. The first round of every loop, and all code
 * outside fixpoint loops, use the full team. Every parallel region of the evaluation asks
 * roundTeam() for its team size, so all regions of a round use the same team (libgomp ends the
 * surplus threads when a smaller team starts and starts new ones for a bigger team).
 *
 * The small team is placed like the threads of a run with that many threads (ThreadPlacement.h):
 * on the fewest L3 groups that hold it, instead of floating over the cores of the full team;
 * the full team gets its CPUs back when it returns (SOUFFLE_ROUND_TEAM_PLACE=0: no placement).
 *
 * Environment: SOUFFLE_ROUND_TEAM=0 turns it off (always the full team);
 * SOUFFLE_ROUND_TEAM_SMALL (default max(16, full/4)), SOUFFLE_ROUND_TEAM_SHRINK_MS (default 20),
 * SOUFFLE_ROUND_TEAM_GROW_MS (default 40). Off when the small team is not smaller than the full one.
 *
 ***********************************************************************/

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#ifdef _OPENMP
#include <omp.h>
#endif

#include "souffle/utility/ThreadPlacement.h"

namespace souffle {
namespace roundteam {

inline int fullTeam() {
#ifdef _OPENMP
    return std::max(1, omp_get_max_threads());
#else
    return 1;
#endif
}

inline long envLong(const char* name, long dflt) {
    const char* e = std::getenv(name);
    if (e == nullptr || *e == 0) {
        return dflt;
    }
    return std::strtol(e, nullptr, 10);
}

inline bool enabled() {
    static const bool on = [] {
        const char* e = std::getenv("SOUFFLE_ROUND_TEAM");
        return !(e != nullptr && std::strcmp(e, "0") == 0);
    }();
    return on;
}

/** Team size of the current round; 0 = the full team. Written by the thread that runs the loop, between regions. */
inline std::atomic<int>& current() {
    static std::atomic<int> c{0};
    return c;
}

struct Loop {
    std::uint64_t t0 = 0;
    bool small = false;
};

inline Loop& loop() {
    static Loop l;
    return l;
}

inline std::uint64_t nowNs() {
    return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
                    .count());
}

/** Threads of the small team (0: no small team in this run). */
inline int smallTeam() {
    static const int v = [] {
        const int full = fullTeam();
        const long s = envLong("SOUFFLE_ROUND_TEAM_SMALL", std::max(16, full / 4));
        if (!enabled() || s < 1 || s >= full) {
            return 0;
        }
        return static_cast<int>(s);
    }();
    return v;
}

inline std::uint64_t shrinkNs() {
    static const std::uint64_t v =
            static_cast<std::uint64_t>(std::max(0L, envLong("SOUFFLE_ROUND_TEAM_SHRINK_MS", 20))) * 1000000ull;
    return v;
}

inline std::uint64_t growNs() {
    static const std::uint64_t v =
            static_cast<std::uint64_t>(std::max(0L, envLong("SOUFFLE_ROUND_TEAM_GROW_MS", 40))) * 1000000ull;
    return v;
}

/** CPU masks of the full and the small team (Linux), taken from the loop thread at the first switch. */
struct Affinity {
    bool ready = false;
    bool on = false;
#ifdef SOUFFLE_THREAD_PLACEMENT_SUPPORTED
    cpu_set_t full;
    cpu_set_t small;
#endif
};

inline Affinity& affinity() {
    static Affinity a;
    return a;
}

inline bool placeOn() {
    static const bool on = [] {
        const char* e = std::getenv("SOUFFLE_ROUND_TEAM_PLACE");
        return !(e != nullptr && std::strcmp(e, "0") == 0);
    }();
    return on;
}

inline void prepareAffinity(int s) {
    Affinity& a = affinity();
    if (a.ready) {
        return;
    }
    a.ready = true;
#ifdef SOUFFLE_THREAD_PLACEMENT_SUPPORTED
    if (!placeOn() || placement::disabledByEnvironment()) {
        return;
    }
    CPU_ZERO(&a.full);
    if (sched_getaffinity(0, sizeof(a.full), &a.full) != 0) {
        return;
    }
    const std::vector<int> cpus = placement::chooseCpus(a.full, static_cast<std::size_t>(s));
    if (cpus.empty()) {
        return;
    }
    CPU_ZERO(&a.small);
    for (int cpu : cpus) {
        CPU_SET(cpu, &a.small);
    }
    a.on = true;
#else
    (void)s;
#endif
}

/** Gives every thread of a team of n threads the small or the full team's CPUs. */
inline void placeTeam(int n, bool small) {
#ifdef SOUFFLE_THREAD_PLACEMENT_SUPPORTED
    Affinity& a = affinity();
    if (!a.on) {
        return;
    }
    const cpu_set_t* m = small ? &a.small : &a.full;
#pragma omp parallel num_threads(n)
    { sched_setaffinity(0, sizeof(cpu_set_t), m); }
#else
    (void)n;
    (void)small;
#endif
}

/** Start of a fixpoint loop: its first round uses the full team. */
inline void loopBegin() {
    current().store(0, std::memory_order_relaxed);
    if (smallTeam() == 0) {
        return;
    }
    Loop& l = loop();
    l.small = false;
    l.t0 = nowNs();
}

/** End of a round of the loop: the team of the next round, from this round's wall time. */
inline void roundEnd() {
    const int s = smallTeam();
    if (s == 0) {
        return;
    }
    Loop& l = loop();
    const std::uint64_t t = nowNs();
    const std::uint64_t w = t - l.t0;
    l.t0 = t;
    if (!l.small && w < shrinkNs()) {
        l.small = true;
        current().store(s, std::memory_order_relaxed);
        prepareAffinity(s);
        placeTeam(s, true);
    } else if (l.small && w >= growNs()) {
        l.small = false;
        current().store(0, std::memory_order_relaxed);
        placeTeam(fullTeam(), false);
    }
}

/** End of a fixpoint loop: back to the full team. */
inline void loopEnd() {
    current().store(0, std::memory_order_relaxed);
    if (loop().small) {
        loop().small = false;
        placeTeam(fullTeam(), false);
    }
}

}  // namespace roundteam

/** Threads for a parallel region opened now: the team of the current round (RoundTeam.h). */
inline int roundTeam() {
    const int c = roundteam::current().load(std::memory_order_relaxed);
    return c > 0 ? c : roundteam::fullTeam();
}

}  // namespace souffle
