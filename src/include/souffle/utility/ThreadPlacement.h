/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file ThreadPlacement.h
 *
 * Compact placement of the OpenMP evaluation threads (Linux only).
 *
 * On CPUs with several last-level caches (e.g. AMD CCDs), evaluation threads that float over
 * all cores of the process write the same B-tree nodes from different caches; every such write
 * is a cross-cache transfer. When the process may run on more cores than it has evaluation
 * threads, compactPlacement() restricts the OpenMP workers to the fewest whole L3 groups that
 * hold one core per thread (groups in CPU order, only CPUs of the process mask; which block
 * of groups depends on the process id, so concurrent processes spread out). Threads still
 * float within those groups. IO threads keep the original mask: they call
 * restoreProcessMask() when they start.
 *
 * Off with SOUFFLE_THREAD_PLACEMENT=off (or 0), and whenever the user binds threads with
 * OMP_PROC_BIND, OMP_PLACES or GOMP_CPU_AFFINITY.
 *
 ***********************************************************************/

#pragma once

#include <cstdlib>
#include <cstring>
#include <string>

#if defined(__linux__) && defined(_OPENMP)
#include <omp.h>
#include <sched.h>
#include <unistd.h>
#include <atomic>
#include <fstream>
#include <map>
#include <set>
#include <utility>
#include <vector>
#define SOUFFLE_THREAD_PLACEMENT_SUPPORTED
#endif

namespace souffle {
namespace placement {

#ifdef SOUFFLE_THREAD_PLACEMENT_SUPPORTED

struct State {
    std::atomic<bool> placed{false};
    cpu_set_t original;
};

inline State& state() {
    static State s;
    return s;
}

/** Read the first integer of a sysfs file; -1 if missing. */
inline long readSysfsLong(const std::string& path) {
    std::ifstream in(path);
    long v = -1;
    if (!(in >> v)) {
        return -1;
    }
    return v;
}

inline bool disabledByEnvironment() {
    if (const char* e = std::getenv("SOUFFLE_THREAD_PLACEMENT")) {
        if (std::strcmp(e, "off") == 0 || std::strcmp(e, "0") == 0) {
            return true;
        }
    }
    return std::getenv("OMP_PROC_BIND") != nullptr || std::getenv("OMP_PLACES") != nullptr ||
           std::getenv("GOMP_CPU_AFFINITY") != nullptr;
}

/**
 * The CPUs for numThreads evaluation threads: the fewest consecutive whole L3 groups (of the
 * process mask, in CPU order) that hold at least numThreads physical cores. Empty if placement
 * would not restrict anything or the topology is unknown.
 */
inline std::vector<int> chooseCpus(const cpu_set_t& mask, std::size_t numThreads) {
    // L3 id -> CPUs in the mask; L3 id -> distinct physical cores (package, core id)
    std::map<long, std::vector<int>> groupCpus;
    std::map<long, std::set<std::pair<long, long>>> groupCores;
    std::vector<long> order;  // L3 ids by first CPU
    std::set<std::pair<long, long>> allCores;
    for (int cpu = 0; cpu < CPU_SETSIZE; cpu++) {
        if (!CPU_ISSET(cpu, &mask)) {
            continue;
        }
        const std::string base = "/sys/devices/system/cpu/cpu" + std::to_string(cpu);
        const long l3 = readSysfsLong(base + "/cache/index3/id");
        const long pkg = readSysfsLong(base + "/topology/physical_package_id");
        const long core = readSysfsLong(base + "/topology/core_id");
        if (l3 < 0 || core < 0) {
            return {};
        }
        // L3 ids are per package on some systems
        const long key = pkg * 100000 + l3;
        if (groupCpus.find(key) == groupCpus.end()) {
            order.push_back(key);
        }
        groupCpus[key].push_back(cpu);
        groupCores[key].insert({pkg, core});
        allCores.insert({pkg, core});
    }
    if (order.size() < 2 || allCores.size() <= numThreads) {
        return {};
    }
    // g = the number of groups needed, counted from the first group
    std::size_t g = 0;
    for (std::size_t cores = 0; g < order.size() && cores < numThreads; g++) {
        cores += groupCores[order[g]].size();
    }
    if (g >= order.size()) {
        return {};
    }
    // The groups form order.size() / g blocks of g consecutive groups. Concurrent processes
    // (e.g. a test suite) would all pile onto the first block, so the block is picked by
    // process id; a block with fewer cores than threads falls back to the first block.
    auto blockCpus = [&](std::size_t b, std::size_t& cores) {
        std::vector<int> cpus;
        cores = 0;
        for (std::size_t i = b * g; i < (b + 1) * g; i++) {
            cpus.insert(cpus.end(), groupCpus[order[i]].begin(), groupCpus[order[i]].end());
            cores += groupCores[order[i]].size();
        }
        return cpus;
    };
    const std::size_t blocks = order.size() / g;
    std::size_t cores = 0;
    std::vector<int> cpus = blockCpus(static_cast<std::size_t>(getpid()) % blocks, cores);
    if (cores < numThreads) {
        cpus = blockCpus(0, cores);
    }
    return cpus;
}

/**
 * Restrict the OpenMP worker threads (numThreads of them, including the calling thread) to
 * the fewest L3 groups that fit them. Call once, outside parallel regions, after the number
 * of threads is set. Returns whether threads were placed.
 */
inline bool compactPlacement(std::size_t numThreads) {
    State& s = state();
    if (s.placed || numThreads < 2 || disabledByEnvironment()) {
        return false;
    }
    cpu_set_t mask;
    CPU_ZERO(&mask);
    if (sched_getaffinity(0, sizeof(mask), &mask) != 0) {
        return false;
    }
    const std::vector<int> cpus = chooseCpus(mask, numThreads);
    if (cpus.empty()) {
        return false;
    }
    cpu_set_t target;
    CPU_ZERO(&target);
    for (int cpu : cpus) {
        CPU_SET(cpu, &target);
    }
    s.original = mask;
    s.placed.store(true, std::memory_order_release);
#pragma omp parallel num_threads(static_cast<int>(numThreads))
    { sched_setaffinity(0, sizeof(target), &target); }
    return true;
}

/** Give the calling thread the mask the process had before compactPlacement(). */
inline void restoreProcessMask() {
    State& s = state();
    if (s.placed.load(std::memory_order_acquire)) {
        sched_setaffinity(0, sizeof(s.original), &s.original);
    }
}

#else

inline bool compactPlacement(std::size_t) {
    return false;
}
inline void restoreProcessMask() {}

#endif

}  // namespace placement
}  // namespace souffle
