/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026 The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file split_loop_test.cpp
 *
 * Tests souffle::SplittingLoop: every tuple of a partitioned B-tree is
 * passed to the body exactly once, with and without splitting, and a
 * loop whose cost sits in one chunk gets split.
 *
 ***********************************************************************/

#include "tests/test.h"

#include "souffle/datastructure/BTree.h"
#include "souffle/utility/ParallelUtil.h"
#include <atomic>
#include <chrono>
#include <memory>
#include <vector>

namespace souffle {
namespace test {

namespace {

using test_set = btree_set<int, detail::comparator<int>, std::allocator<int>, 16>;

/**
 * Runs a SplittingLoop over set.getChunks(chunks) on `threads` threads. Elements in
 * [heavyLo, heavyHi) cost `heavyMicros` each. Returns how often each element was seen.
 */
std::vector<int> runLoop(const test_set& set, int n, std::size_t chunks, std::size_t block, int threads,
        int heavyLo, int heavyHi, int heavyMicros, std::size_t* splits = nullptr) {
    std::unique_ptr<std::atomic<int>[]> seen(new std::atomic<int>[n]);
    for (int i = 0; i < n; i++) {
        seen[i] = 0;
    }
    auto part = set.getChunks(chunks);
    SplittingLoop<std::decay_t<decltype(part)>::value_type> loop(part, block);
#ifdef _OPENMP
#pragma omp parallel num_threads(threads)
#endif
    {
        loop.run([&](auto& blk) {
            for (const auto& x : blk) {
                seen[x]++;
                if (x >= heavyLo && x < heavyHi) {
                    auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(heavyMicros);
                    while (std::chrono::steady_clock::now() < until) {
                    }
                }
            }
        });
    }
    if (splits) {
        *splits = loop.splits();
    }
    std::vector<int> res(n);
    for (int i = 0; i < n; i++) {
        res[i] = seen[i];
    }
    (void)threads;
    return res;
}

}  // namespace

TEST(SplittingLoop, EveryTupleOnce) {
    for (int n : {0, 1, 2, 31, 32, 33, 64, 65, 1000, 100000}) {
        test_set set;
        for (int i = 0; i < n; i++) {
            set.insert(i);
        }
        for (std::size_t chunks : {1, 7, 400}) {
            for (std::size_t block : {0, 1, 2, 32}) {
                for (int threads : {1, 3, 8}) {
                    // heavy run at the end, so other threads go idle and splitting kicks in
                    auto seen = runLoop(set, n, chunks, block, threads, n - n / 10, n, 2);
                    int bad = 0;
                    for (int i = 0; i < n; i++) {
                        bad += seen[i] != 1;
                    }
                    EXPECT_EQ(0, bad);
                }
            }
        }
    }
}

TEST(SplittingLoop, SkewedChunkIsSplit) {
    const int n = 20000;
    test_set set;
    for (int i = 0; i < n; i++) {
        set.insert(i);
    }
    // all cost in the last 2000 elements, which fall into the last of 8 chunks
    std::size_t splits = 0;
    auto seen = runLoop(set, n, 8, 8, 4, n - 2000, n, 20, &splits);
    int bad = 0;
    for (int i = 0; i < n; i++) {
        bad += seen[i] != 1;
    }
    EXPECT_EQ(0, bad);
#ifdef _OPENMP
    EXPECT_TRUE(splits > 0);
#endif

    // block 0: never split
    splits = 1;
    seen = runLoop(set, n, 8, 0, 4, n - 200, n, 5, &splits);
    EXPECT_EQ(0u, splits);
}

}  // namespace test
}  // namespace souffle
