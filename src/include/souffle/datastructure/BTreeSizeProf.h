/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file BTreeSizeProf.h
 *
 * Compile-time switch SOUFFLE_PROF_BTREE_SIZE: counts B-tree size() calls,
 * the entries they return and the nanoseconds they take, and prints the
 * totals to stderr at program exit. Off by default; no cost when off.
 *
 ***********************************************************************/

#pragma once

#ifdef SOUFFLE_PROF_BTREE_SIZE
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#ifdef _OPENMP
#include <omp.h>
#endif

namespace souffle::detail {

struct BTreeSizeProf {
    std::atomic<uint64_t> calls{0}, ns{0}, entries{0}, serialCalls{0}, serialNs{0}, maxNs{0};
    ~BTreeSizeProf() {
        std::fprintf(stderr,
                "btree-size: calls=%llu seconds=%.6f entries=%llu serial-calls=%llu serial-seconds=%.6f "
                "max-call-ms=%.3f\n",
                (unsigned long long)calls.load(), ns.load() * 1e-9, (unsigned long long)entries.load(),
                (unsigned long long)serialCalls.load(), serialNs.load() * 1e-9, maxNs.load() * 1e-6);
    }
    static BTreeSizeProf& get() {
        static BTreeSizeProf p;
        return p;
    }
    static uint64_t now() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count();
    }
    void add(uint64_t t, uint64_t n) {
        calls.fetch_add(1, std::memory_order_relaxed);
        ns.fetch_add(t, std::memory_order_relaxed);
        entries.fetch_add(n, std::memory_order_relaxed);
        bool serial = true;
#ifdef _OPENMP
        serial = omp_in_parallel() == 0;
#endif
        if (serial) {
            serialCalls.fetch_add(1, std::memory_order_relaxed);
            serialNs.fetch_add(t, std::memory_order_relaxed);
        }
        uint64_t m = maxNs.load(std::memory_order_relaxed);
        while (t > m && !maxNs.compare_exchange_weak(m, t, std::memory_order_relaxed)) {
        }
    }
};

}  // namespace souffle::detail

#define SOUFFLE_BTREE_SIZE_PROF(expr)                                     \
    do {                                                                  \
        const uint64_t bszT0 = ::souffle::detail::BTreeSizeProf::now();   \
        const size_type bszN = (expr);                                    \
        ::souffle::detail::BTreeSizeProf::get().add(                      \
                ::souffle::detail::BTreeSizeProf::now() - bszT0, bszN);   \
        return bszN;                                                      \
    } while (0)
#else
#define SOUFFLE_BTREE_SIZE_PROF(expr) return (expr)
#endif
