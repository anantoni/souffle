/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file btree_count_test.cpp
 *
 * The exact element count of B-trees (BTreeCount.h): every write path keeps
 * size() equal to a walk over the tree.
 *
 ***********************************************************************/

#include "tests/test.h"

#include "souffle/datastructure/BTree.h"
#include "souffle/datastructure/BTreeCount.h"
#include "souffle/datastructure/BTreeDelete.h"
#include <algorithm>
#include <cstddef>
#include <random>
#include <set>
#include <vector>
#ifdef _OPENMP
#include <omp.h>
#endif

namespace souffle::test {

using count_set = btree_set<int, detail::comparator<int>, std::allocator<int>, 16>;
using count_multiset = btree_multiset<int, detail::comparator<int>, std::allocator<int>, 16>;
using count_delete_set = btree_delete_set<int, detail::comparator<int>, std::allocator<int>, 16>;

template <class T>
static std::size_t walk(const T& t) {
    std::size_t n = 0;
    for (auto it = t.begin(); it != t.end(); ++it) {
        n++;
    }
    return n;
}

static std::vector<int> randomKeys(std::size_t n, int range, unsigned seed) {
    std::mt19937 gen(seed);
    std::uniform_int_distribution<int> d(0, range);
    std::vector<int> v(n);
    for (auto& x : v) {
        x = d(gen);
    }
    return v;
}

TEST(BTreeCount, Sequential) {
    count_set t;
    EXPECT_EQ(0u, t.size());
    const auto keys = randomKeys(20000, 5000, 1);
    std::set<int> ref;
    {
        count_set::operation_hints h;
        for (int k : keys) {
            EXPECT_EQ(ref.insert(k).second, t.insert(k, h));
        }
    }
    EXPECT_EQ(ref.size(), t.size());
    EXPECT_EQ(walk(t), t.size());
    t.checkCount("Sequential", 0);

    // hint-less inserts count at once
    EXPECT_FALSE(t.insert(*ref.begin()));
    EXPECT_TRUE(t.insert(-1));
    EXPECT_EQ(ref.size() + 1, t.size());
    t.checkCount("Sequential", 0);
}

TEST(BTreeCount, ClearSwapCopyMoveLoad) {
    count_set a, b;
    for (int i = 0; i < 1000; i++) {
        a.insert(i);
    }
    for (int i = 0; i < 10; i++) {
        b.insert(i);
    }
    a.swap(b);
    EXPECT_EQ(10u, a.size());
    EXPECT_EQ(1000u, b.size());
    a.checkCount("a", 0);
    b.checkCount("b", 0);

    count_set c(b);
    EXPECT_EQ(1000u, c.size());
    count_set d;
    d = b;
    EXPECT_EQ(1000u, d.size());
    count_set e(std::move(d));
    EXPECT_EQ(1000u, e.size());
    EXPECT_EQ(0u, d.size());
    d.checkCount("d", 0);
    e.checkCount("e", 0);

    b.clear();
    EXPECT_EQ(0u, b.size());
    b.insert(5);
    EXPECT_EQ(1u, b.size());

    std::vector<int> sorted;
    for (int i = 0; i < 777; i++) {
        sorted.push_back(2 * i);
    }
    auto l = count_set::load(sorted.begin(), sorted.end());
    EXPECT_EQ(777u, l.size());
    l.checkCount("load", 0);
    EXPECT_TRUE(l.insert(1));
    EXPECT_EQ(778u, l.size());

    count_set r(sorted.begin(), sorted.end());
    EXPECT_EQ(777u, r.size());
}

TEST(BTreeCount, Multiset) {
    count_multiset m;
    for (int i = 0; i < 3000; i++) {
        m.insert(i % 100);
    }
    EXPECT_EQ(3000u, m.size());
    EXPECT_EQ(walk(m), m.size());
}

TEST(BTreeCount, Erase) {
    count_delete_set t;
    for (int i = 0; i < 5000; i++) {
        t.insert(i);
    }
    EXPECT_EQ(5000u, t.size());
    std::size_t erased = 0;
    for (int i = 0; i < 5000; i += 3) {
        erased += t.erase(i);
    }
    EXPECT_EQ(5000u - erased, t.size());
    EXPECT_EQ(walk(t), t.size());
    t.checkCount("Erase", 0);
    EXPECT_EQ(0u, t.erase(0));
    EXPECT_EQ(5000u - erased, t.size());
    t.clear();
    EXPECT_EQ(0u, t.size());
}

TEST(BTreeCount, ParallelHints) {
    const auto keys = randomKeys(400000, 150000, 2);
    const std::set<int> ref(keys.begin(), keys.end());
    count_set t;
    count_delete_set td;
#pragma omp parallel
    {
        count_set::operation_hints h;
        count_delete_set::operation_hints hd;
#pragma omp for
        for (std::size_t i = 0; i < keys.size(); i++) {
            t.insert(keys[i], h);
            td.insert(keys[i], hd);
        }
    }
    EXPECT_EQ(ref.size(), t.size());
    EXPECT_EQ(ref.size(), td.size());
    t.checkCount("ParallelHints", 0);
    td.checkCount("ParallelHints", 1);
}

TEST(BTreeCount, ParallelBatch) {
    const auto keys = randomKeys(400000, 150000, 3);
    const std::set<int> ref(keys.begin(), keys.end());
    count_set t, u;
#pragma omp parallel
    {
        CountBatch batch;
#pragma omp for
        for (std::size_t i = 0; i < keys.size(); i++) {
            t.insert(keys[i]);
            u.insert(keys[i] + 1);
        }
    }
    EXPECT_EQ(ref.size(), t.size());
    EXPECT_EQ(ref.size(), u.size());

    // without a batch: one atomic add per new element
    count_set v;
#pragma omp parallel for
    for (std::size_t i = 0; i < keys.size(); i++) {
        v.insert(keys[i]);
    }
    EXPECT_EQ(ref.size(), v.size());
}

TEST(BTreeCount, HintsCopyMove) {
    count_set t;
    count_set::operation_hints h;
    t.insert(1, h);
    t.insert(2, h);
    {
        count_set::operation_hints copy(h);  // takes no pending count
        count_set::operation_hints moved(std::move(h));  // takes it
        h.flushCount();  // nothing left to add: size() here would fail the size check (2 entries, count 0)
        copy.flushCount();
    }
    EXPECT_EQ(2u, t.size());
    t.checkCount("HintsCopyMove", 0);
}

TEST(BTreeCount, BulkLoadAndParallelClear) {
    // bulkLoad into an empty tree counts the built tree once; clearParallel sets the count to 0,
    // also when it frees a big tree with tasks of its own parallel region
    for (std::size_t n : {0, 1, 17, 1000, 300000}) {
        std::vector<int> keys(n);
        for (std::size_t i = 0; i < n; i++) {
            keys[i] = static_cast<int>(2 * i);
        }
        for (unsigned fill : {100u, 60u}) {
            count_set t;
            t.bulkLoad(n, [&](std::size_t i) -> const int& { return keys[i]; }, fill);
            EXPECT_EQ(n, t.size());
            EXPECT_EQ(walk(t), t.size());
            t.checkCount("BulkLoad", 0);
            // later inserts count on top of the loaded count
            {
                count_set::operation_hints h;
                t.insert(-1, h);
                t.insert(keys.empty() ? -1 : keys[0], h);  // present unless n == 0, then a repeat of -1
            }
            EXPECT_EQ(n + 1, t.size());
            t.checkCount("BulkLoad", 0);
            t.clearParallel();
            EXPECT_EQ(0u, t.size());
            t.checkCount("ParallelClear", 0);
            EXPECT_TRUE(t.insert(5));
            EXPECT_EQ(1u, t.size());
            t.checkCount("ParallelClear", 0);
        }
    }
}

}  // namespace souffle::test
