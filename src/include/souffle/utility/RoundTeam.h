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
    } else if (l.small && w >= growNs()) {
        l.small = false;
        current().store(0, std::memory_order_relaxed);
    }
}

/** End of a fixpoint loop: back to the full team. */
inline void loopEnd() {
    current().store(0, std::memory_order_relaxed);
    loop().small = false;
}

}  // namespace roundteam

/** Threads for a parallel region opened now: the team of the current round (RoundTeam.h). */
inline int roundTeam() {
    const int c = roundteam::current().load(std::memory_order_relaxed);
    return c > 0 ? c : roundteam::fullTeam();
}

}  // namespace souffle
