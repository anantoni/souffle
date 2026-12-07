/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file bulk_insert_test.cpp
 *
 * Tests of the partitioned bulk inserts (BulkInsert.h) on a relation type shaped like
 * the synthesiser's direct B-tree relations: a full master index, a second full index
 * and a partial (multiset) index.
 *
 ***********************************************************************/

#include "tests/test.h"

#include "souffle/RamTypes.h"
#include "souffle/datastructure/BTree.h"
#include "souffle/datastructure/BulkInsert.h"
#include "souffle/utility/ParallelUtil.h"
#include <algorithm>
#include <cstdlib>
#include <random>
#include <set>
#include <vector>

namespace souffle {
namespace test {

namespace {

using t_tuple = Tuple<RamDomain, 3>;

template <std::size_t A, std::size_t B, std::size_t C, std::size_t N>
struct Cmp {
    static constexpr std::size_t order[3] = {A, B, C};
    int operator()(const t_tuple& a, const t_tuple& b) const {
        for (std::size_t i = 0; i < N; i++) {
            if (a[order[i]] < b[order[i]]) return -1;
            if (a[order[i]] > b[order[i]]) return 1;
        }
        return 0;
    }
    bool less(const t_tuple& a, const t_tuple& b) const {
        return (*this)(a, b) < 0;
    }
    bool equal(const t_tuple& a, const t_tuple& b) const {
        return (*this)(a, b) == 0;
    }
};

/** Same shape as a generated direct relation with indexes [0,1,2], [2,0,1] and [1]. */
struct Rel {
    using t_tuple = test::t_tuple;
    using t_comparator_0 = Cmp<0, 1, 2, 3>;
    using t_comparator_1 = Cmp<2, 0, 1, 3>;
    using t_comparator_2 = Cmp<1, 0, 0, 1>;
    using t_ind_0 = btree_set<t_tuple, t_comparator_0>;
    using t_ind_1 = btree_set<t_tuple, t_comparator_1>;
    using t_ind_2 = btree_multiset<t_tuple, t_comparator_2>;
    t_ind_0 ind_0;
    t_ind_1 ind_1;
    t_ind_2 ind_2;
    struct context {
        t_ind_0::operation_hints h0;
        t_ind_1::operation_hints h1;
        t_ind_2::operation_hints h2;
    };
    context createContext() {
        return context();
    }
    bool insert(const t_tuple& t, context& h) {
        if (ind_0.insert(t, h.h0)) {
            ind_1.insert(t, h.h1);
            ind_2.insert(t, h.h2);
            return true;
        }
        return false;
    }
    std::vector<range<t_ind_0::iterator>> partition() const {
        return ind_0.getChunks(400);
    }
    t_ind_0::iterator begin() const {
        return ind_0.begin();
    }
    t_ind_0::iterator end() const {
        return ind_0.end();
    }
    static constexpr std::size_t BulkIndexCount = 3;
    static constexpr std::size_t BulkMasterIndex = 0;
    template <class F>
    void bulkWithIndex(std::size_t k, F&& f) {
        switch (k) {
            case 0: f(ind_0, t_comparator_0()); break;
            case 1: f(ind_1, t_comparator_1()); break;
            case 2: f(ind_2, t_comparator_2()); break;
            default: break;
        }
    }
};

std::vector<t_tuple> randomTuples(std::size_t n, unsigned seed, RamDomain range) {
    std::mt19937 gen(seed);
    std::uniform_int_distribution<RamDomain> dist(0, range);
    std::vector<t_tuple> res(n);
    for (auto& t : res) {
        t = t_tuple{{dist(gen), dist(gen), dist(gen)}};
    }
    return res;
}

template <class Ind>
std::vector<t_tuple> contents(const Ind& ind) {
    return std::vector<t_tuple>(ind.begin(), ind.end());
}

/** Every index holds exactly the tuples of expected, each once, in its order. */
bool relationHolds(const Rel& rel, const std::set<t_tuple>& expected) {
    std::vector<t_tuple> exp(expected.begin(), expected.end());
    if (contents(rel.ind_0) != exp) {
        return false;
    }
    auto c1 = contents(rel.ind_1);
    auto c2 = contents(rel.ind_2);
    if (!std::is_sorted(c1.begin(), c1.end(), [](auto& a, auto& b) { return Rel::t_comparator_1().less(a, b); }) ||
            !std::is_sorted(c2.begin(), c2.end(), [](auto& a, auto& b) { return Rel::t_comparator_2().less(a, b); })) {
        return false;
    }
    std::sort(c1.begin(), c1.end());
    std::sort(c2.begin(), c2.end());
    return c1 == exp && c2 == exp;
}

}  // namespace

TEST(BulkInsert, FlushBuffers) {
#ifdef _OPENMP
    omp_set_num_threads(8);
#endif
    for (std::size_t n : {0, 1, 10, 1000, 5000, 200000}) {
        // duplicates within and across threads, and tuples already in the relation
        auto tuples = randomTuples(n, static_cast<unsigned>(n), 300);
        Rel rel;
        std::set<t_tuple> expected;
        auto ctx = rel.createContext();
        for (std::size_t i = 0; i < n / 4; i++) {
            rel.insert(tuples[i], ctx);
            expected.insert(tuples[i]);
        }
        bulk::InsertBuffer<t_tuple> buf;
#pragma omp parallel for schedule(dynamic, 64)
        for (std::size_t i = 0; i < n; i++) {
            buf.push(tuples[i]);
        }
        expected.insert(tuples.begin(), tuples.end());
        bulk::flush(rel, buf);
        EXPECT_TRUE(relationHolds(rel, expected));
        for (auto& l : buf.getLanes()) {
            EXPECT_TRUE(l.v.empty());
        }
        // a second round reuses the buffer
        auto more = randomTuples(n, static_cast<unsigned>(n + 1), 400);
#pragma omp parallel for schedule(dynamic, 64)
        for (std::size_t i = 0; i < n; i++) {
            buf.push(more[i]);
        }
        expected.insert(more.begin(), more.end());
        bulk::flush(rel, buf);
        EXPECT_TRUE(relationHolds(rel, expected));
    }
}

TEST(BulkInsert, Merge) {
#ifdef _OPENMP
    omp_set_num_threads(8);
#endif
    for (std::size_t n : {0, 1, 10, 1000, 5000, 200000}) {
        auto tuples = randomTuples(n, static_cast<unsigned>(3 * n + 7), 200);
        Rel src;
        Rel dst;
        std::set<t_tuple> expected;
        auto cs = src.createContext();
        auto cd = dst.createContext();
        for (std::size_t i = 0; i < n; i++) {
            src.insert(tuples[i], cs);
            // overlap: a third of the tuples are already in dst
            if (i % 3 == 0) {
                dst.insert(tuples[i], cd);
            }
        }
        auto extra = randomTuples(n / 2, static_cast<unsigned>(n + 11), 200);
        for (const auto& t : extra) {
            dst.insert(t, cd);
        }
        expected.insert(tuples.begin(), tuples.end());
        expected.insert(extra.begin(), extra.end());
        bulk::merge(dst, src);
        EXPECT_TRUE(relationHolds(dst, expected));
        EXPECT_TRUE(relationHolds(src, std::set<t_tuple>(tuples.begin(), tuples.end())));
    }
}

TEST(BulkInsert, Group) {
#ifdef _OPENMP
    omp_set_num_threads(8);
#endif
    // several flushes and merges of different sizes in one group, against std::set
    const std::vector<std::size_t> sizes = {0, 1, 10, 1000, 5000, 200000};
    const std::size_t R = sizes.size();
    std::vector<Rel> flushRels(R), mergeDst(R), mergeSrc(R);
    std::vector<bulk::InsertBuffer<t_tuple>> bufs(R);
    std::vector<std::set<t_tuple>> flushExp(R), mergeExp(R);
    for (std::size_t r = 0; r < R; r++) {
        const std::size_t n = sizes[r];
        auto tuples = randomTuples(n, static_cast<unsigned>(17 * n + r), 300);
        auto ctx = flushRels[r].createContext();
        for (std::size_t i = 0; i < n / 4; i++) {
            flushRels[r].insert(tuples[i], ctx);
        }
        auto& buf = bufs[r];
#pragma omp parallel for schedule(dynamic, 64)
        for (std::size_t i = 0; i < n; i++) {
            buf.push(tuples[i]);
        }
        flushExp[r].insert(tuples.begin(), tuples.end());

        auto src = randomTuples(n, static_cast<unsigned>(5 * n + r), 200);
        auto cs = mergeSrc[r].createContext();
        auto cd = mergeDst[r].createContext();
        for (std::size_t i = 0; i < n; i++) {
            mergeSrc[r].insert(src[i], cs);
            if (i % 3 == 0) {
                mergeDst[r].insert(src[i], cd);
            }
        }
        mergeExp[r].insert(src.begin(), src.end());
    }
    bulk::Group group;
    for (std::size_t r = 0; r < R; r++) {
        group.flush(flushRels[r], bufs[r]);
        group.merge(mergeDst[r], mergeSrc[r]);
    }
    group.run();
    for (std::size_t r = 0; r < R; r++) {
        EXPECT_TRUE(relationHolds(flushRels[r], flushExp[r]));
        EXPECT_TRUE(relationHolds(mergeDst[r], mergeExp[r]));
        EXPECT_TRUE(relationHolds(mergeSrc[r], mergeExp[r]));
        for (auto& l : bufs[r].getLanes()) {
            EXPECT_TRUE(l.v.empty());
        }
    }
}

TEST(ParallelUtil, WorthIt) {
    Rel rel;
    auto ctx = rel.createContext();
    EXPECT_FALSE(parallelWorthIt(rel.partition()));
    rel.insert(t_tuple{{1, 2, 3}}, ctx);
    // default threshold forks for any work unless SOUFFLE_PAR_MIN_TUPLES says otherwise
    EXPECT_EQ(parallelWorthIt(rel.partition()), parallelMinTuples() <= 1);
}

}  // namespace test
}  // namespace souffle
