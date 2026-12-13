/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026 The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file rule_group_test.cpp
 *
 * Tests souffle::RuleGroup: several SplittingLoops and SerialTasks in one
 * parallel region. Every tuple of every loop is passed exactly once, every
 * serial task runs exactly once, a loop whose cost sits at its end is split
 * and helped by threads that are through with the other rules, and each task
 * can also run on its own (the SOUFFLE_CONCURRENT_RULES=0 path). A timed
 * group (BasicRuleGroup<N>, live run data) charges each task its thread time.
 *
 ***********************************************************************/

#include "tests/test.h"

#include "souffle/datastructure/BTree.h"
#include "souffle/utility/ParallelUtil.h"
#include <atomic>
#include <chrono>
#include <memory>
#include <vector>

#ifdef _OPENMP
#include <omp.h>
#endif

namespace souffle {
namespace test {

namespace {

using test_set = btree_set<int, detail::comparator<int>, std::allocator<int>, 16>;

void spin(int micros) {
    auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(micros);
    while (std::chrono::steady_clock::now() < until) {
    }
}

struct Counts {
    explicit Counts(int n) : n(n), seen(new std::atomic<int>[n]) {
        for (int i = 0; i < n; i++) {
            seen[i] = 0;
        }
    }
    int bad() const {
        int b = 0;
        for (int i = 0; i < n; i++) {
            b += seen[i] != 1;
        }
        return b;
    }
    int n;
    std::unique_ptr<std::atomic<int>[]> seen;
};

test_set makeSet(int n) {
    test_set set;
    for (int i = 0; i < n; i++) {
        set.insert(i);
    }
    return set;
}

/**
 * Three loops (sizes n0, n1, n2; the last 10% of loop 2 cost `heavyMicros` each) and two serial
 * tasks in one RuleGroup on `threads` threads. With alone = true every task runs on its own
 * instead (runAlone). Returns the number of bad counts; *splits2 gets the splits of loop 2.
 */
int runGroup(int n0, int n1, int n2, std::size_t chunks, std::size_t block, int threads, int heavyMicros,
        bool alone, std::size_t* splits2 = nullptr) {
#ifdef _OPENMP
    omp_set_num_threads(threads);
#endif
    (void)threads;
    test_set s0 = makeSet(n0), s1 = makeSet(n1), s2 = makeSet(n2);
    Counts c0(n0), c1(n1), c2(n2);
    std::atomic<int> serialA{0}, serialB{0};
    auto p0 = s0.getChunks(chunks);
    auto p1 = s1.getChunks(chunks);
    auto p2 = s2.getChunks(chunks);
    using Chunk = std::decay_t<decltype(p0)>::value_type;
    RuleGroup group;
    SplittingLoop<Chunk> l0(p0, group.state(), block);
    SplittingLoop<Chunk> l1(p1, group.state(), block);
    SplittingLoop<Chunk> l2(p2, group.state(), block);
    SerialTask sa, sb;
    auto body = [](Counts& c, int heavyFrom, int micros) {
        return [&c, heavyFrom, micros](auto& blk) {
            for (const auto& x : blk) {
                c.seen[x]++;
                if (x >= heavyFrom) {
                    spin(micros);
                }
            }
        };
    };
    auto t0 = [&](int mode) { l0.step(mode, body(c0, n0, 0)); };
    auto t1 = [&](int mode) { l1.step(mode, body(c1, n1, 0)); };
    auto t2 = [&](int mode) { l2.step(mode, body(c2, n2 - n2 / 10, heavyMicros)); };
    auto ta = [&](int mode) {
        if (sa.take(mode)) {
            serialA++;
        }
    };
    auto tb = [&](int mode) {
        if (sb.take(mode)) {
            spin(50);
            serialB++;
        }
    };
    if (alone) {
        l0.runAlone(t0);
        sa.runAlone(ta);
        l1.runAlone(t1);
        sb.runAlone(tb);
        l2.runAlone(t2);
    } else {
        group.run(groupTask(l0, t0), groupTask(sa, ta), groupTask(l1, t1), groupTask(sb, tb), groupTask(l2, t2));
    }
    if (splits2 != nullptr) {
        *splits2 = l2.splits();
    }
    return c0.bad() + c1.bad() + c2.bad() + (serialA != 1) + (serialB != 1);
}

}  // namespace

TEST(RuleGroup, EveryTupleOnce) {
    for (int n : {0, 1, 33, 1000, 50000}) {
        for (std::size_t chunks : {1, 7, 400}) {
            for (std::size_t block : {0, 2, 32}) {
                for (int threads : {1, 3, 8}) {
                    EXPECT_EQ(0, runGroup(n, n / 3, n, chunks, block, threads, 1, false));
                    EXPECT_EQ(0, runGroup(0, n, 7, chunks, block, threads, 1, false));
                }
            }
        }
    }
}

TEST(RuleGroup, EachTaskAlone) {
    for (int n : {0, 1, 1000, 50000}) {
        for (int threads : {1, 4}) {
            EXPECT_EQ(0, runGroup(n, n, n, 400, 2, threads, 1, true));
        }
    }
}

TEST(RuleGroup, SkewedLoopIsHelped) {
    // the cost of loop 2 sits in its last 10%, which falls into its last of 4 chunks
    std::size_t splits = 0;
    EXPECT_EQ(0, runGroup(5000, 5000, 20000, 4, 8, 4, 20, false, &splits));
#ifdef _OPENMP
    EXPECT_TRUE(splits > 0);
#endif
}

TEST(RuleGroup, ManyRepeats) {
    // many short groups in a row, as in a fixpoint loop
    for (int r = 0; r < 300; r++) {
        EXPECT_EQ(0, runGroup(r % 7, 50, r * 13 % 500, 400, 2, 8, 0, false));
    }
}

TEST(RuleGroup, TimedGroupRanksTasks) {
    // a cheap loop, a loop with 20 us per tuple and a serial task of 2 ms: the costs rank them
#ifdef _OPENMP
    omp_set_num_threads(4);
#endif
    for (int r = 0; r < 3; r++) {
        test_set s0 = makeSet(4000), s1 = makeSet(2000);
        Counts c0(4000), c1(2000);
        auto p0 = s0.getChunks(64);
        auto p1 = s1.getChunks(64);
        using Chunk = std::decay_t<decltype(p0)>::value_type;
        BasicRuleGroup<3> group;
        SplittingLoop<Chunk> l0(p0, group.state(), 2);
        SplittingLoop<Chunk> l1(p1, group.state(), 2);
        SerialTask sa;
        auto t0 = [&](int mode) {
            l0.step(mode, [&](auto& blk) {
                for (const auto& x : blk) c0.seen[x]++;
            });
        };
        auto t1 = [&](int mode) {
            l1.step(mode, [&](auto& blk) {
                for (const auto& x : blk) {
                    c1.seen[x]++;
                    spin(20);
                }
            });
        };
        auto ta = [&](int mode) {
            if (sa.take(mode)) spin(2000);
        };
        group.run(groupTask(l0, t0), groupTask(l1, t1), groupTask(sa, ta));
        EXPECT_EQ(0, c0.bad() + c1.bad());
        EXPECT_TRUE(group.cost(1) > group.cost(0));
        EXPECT_TRUE(group.cost(1) > group.cost(2));
        EXPECT_TRUE(group.cost(2) > group.cost(0));
        EXPECT_EQ(group.costTotal(), group.cost(0) + group.cost(1) + group.cost(2));
    }
}

}  // namespace test
}  // namespace souffle
