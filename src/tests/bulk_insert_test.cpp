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
#include "souffle/datastructure/DupFilter.h"
#include "souffle/datastructure/LambdaBTree.h"
#include "souffle/utility/ParallelUtil.h"
#include <algorithm>
#include <cstdlib>
#include <functional>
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

// the batched insert does not call a LambdaBTree functor: bulk inserts must not use it there
static_assert(!bulk::detail::HasInsertBatch<
              LambdaBTreeSet<t_tuple, std::function<RamDomain(t_tuple&)>, Cmp<0, 1, 2, 3>>, t_tuple>::value);
static_assert(bulk::detail::HasInsertBatch<btree_set<t_tuple, Cmp<0, 1, 2, 3>>, t_tuple>::value);

/** Same shape as a generated direct relation with indexes [0,1,2], [2,0,1] and [1] ([1,2,0] with all sets). */
struct Rel {
    using t_tuple = test::t_tuple;
    using t_comparator_0 = Cmp<0, 1, 2, 3>;
    using t_comparator_1 = Cmp<2, 0, 1, 3>;
#ifdef SOUFFLE_BULK_TEST_ALL_SETS
    // all indexes full-order sets: the all-index insert path
    using t_comparator_2 = Cmp<1, 2, 0, 3>;
#else
    using t_comparator_2 = Cmp<1, 0, 0, 1>;
#endif
    using t_ind_0 = btree_set<t_tuple, t_comparator_0>;
    using t_ind_1 = btree_set<t_tuple, t_comparator_1>;
#ifdef SOUFFLE_BULK_TEST_ALL_SETS
    using t_ind_2 = btree_set<t_tuple, t_comparator_2>;
#else
    using t_ind_2 = btree_multiset<t_tuple, t_comparator_2>;
#endif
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

TEST(BulkInsert, BulkLoad) {
#ifdef _OPENMP
    omp_set_num_threads(8);
#endif
    using Set = btree_set<t_tuple, Rel::t_comparator_0>;
    // sizes around the node capacity and its powers, then large random sets
    std::vector<std::size_t> sizes;
    for (std::size_t n = 1; n < 200; n++) {
        sizes.push_back(n);
    }
    for (std::size_t n : {1000, 4097, 20000, 100000, 300000}) {
        sizes.push_back(n);
    }
    for (std::size_t n : sizes) {
        auto raw = randomTuples(n, static_cast<unsigned>(n * 13 + 1), 1000);
        std::set<t_tuple> exp(raw.begin(), raw.end());
        std::vector<t_tuple> keys(exp.begin(), exp.end());
        Set set;
        // every third size leaves room in the nodes (60% fill)
        const unsigned fill = n % 3 == 0 ? 60 : 100;
        auto load = [&]() {
            set.bulkLoad(keys.size(), [&](std::size_t i) -> const t_tuple& { return keys[i]; }, fill);
        };
        if (n % 2 == 0) {
            // inside a parallel region: the leaves are filled by tasks
#pragma omp parallel
#pragma omp single
            load();
        } else {
            load();
        }
        EXPECT_TRUE(set.check());
        EXPECT_EQ(contents(set), keys);
        EXPECT_EQ(set.size(), keys.size());
        for (const auto& k : keys) {
            EXPECT_TRUE(set.contains(k));
        }
        // the loaded tree takes ordinary inserts (with splits) afterwards, also concurrent ones
        auto more = randomTuples(n, static_cast<unsigned>(n * 7 + 5), 1200);
#pragma omp parallel
        {
            Set::operation_hints h;
#pragma omp for schedule(dynamic, 16)
            for (std::size_t i = 0; i < more.size(); i++) {
                set.insert(more[i], h);
            }
        }
        exp.insert(more.begin(), more.end());
        EXPECT_TRUE(set.check());
        EXPECT_EQ(contents(set), std::vector<t_tuple>(exp.begin(), exp.end()));
    }
}

TEST(BulkInsert, IntoEmpty) {
#ifdef _OPENMP
    omp_set_num_threads(8);
#endif
    // flushes and merges into empty relations take the bulk load path (plain and in a group)
    for (bool grouped : {false, true}) {
        for (std::size_t n : {1, 10, 1000, 5000, 200000}) {
            auto tuples = randomTuples(n, static_cast<unsigned>(n + grouped), 300);
            std::set<t_tuple> expected(tuples.begin(), tuples.end());
            Rel flushed;
            bulk::InsertBuffer<t_tuple> buf;
#pragma omp parallel for schedule(dynamic, 64)
            for (std::size_t i = 0; i < n; i++) {
                buf.push(tuples[i]);
            }
            Rel src;
            auto cs = src.createContext();
            for (const auto& t : tuples) {
                src.insert(t, cs);
            }
            Rel merged;
            if (grouped) {
                bulk::Group group;
                group.flush(flushed, buf);
                group.merge(merged, src);
                group.run();
            } else {
                bulk::flush(flushed, buf);
                bulk::merge(merged, src);
            }
            EXPECT_TRUE(relationHolds(flushed, expected));
            EXPECT_TRUE(relationHolds(merged, expected));
            EXPECT_TRUE(flushed.ind_0.check());
            EXPECT_TRUE(merged.ind_0.check());
            // later rounds insert into the loaded trees
            auto more = randomTuples(n, static_cast<unsigned>(n + 99), 400);
#pragma omp parallel for schedule(dynamic, 64)
            for (std::size_t i = 0; i < n; i++) {
                buf.push(more[i]);
            }
            bulk::flush(flushed, buf);
            expected.insert(more.begin(), more.end());
            EXPECT_TRUE(relationHolds(flushed, expected));
        }
    }
}

TEST(BulkInsert, ClearGroup) {
#ifdef _OPENMP
    omp_set_num_threads(8);
#endif
    // concurrent clears of big and small trees; big trees are freed by nested tasks
    const std::vector<std::size_t> sizes = {0, 1, 100, 5000, 300000, 300000};
    std::vector<Rel> rels(sizes.size());
    for (std::size_t r = 0; r < sizes.size(); r++) {
        auto tuples = randomTuples(sizes[r], static_cast<unsigned>(r + 3), 1000);
        auto ctx = rels[r].createContext();
        for (const auto& t : tuples) {
            rels[r].insert(t, ctx);
        }
    }
    for (int round = 0; round < 2; round++) {
        bulk::ClearGroup cg;
        for (auto& rel : rels) {
            cg.add([&rel]() {
                rel.ind_0.clear();
                rel.ind_1.clear();
                rel.ind_2.clear();
            });
        }
        cg.run();
        for (auto& rel : rels) {
            EXPECT_TRUE(rel.ind_0.empty());
            EXPECT_TRUE(rel.ind_1.empty());
            EXPECT_TRUE(rel.ind_2.empty());
        }
        // refill for the second round
        for (std::size_t r = 0; r < sizes.size(); r++) {
            auto tuples = randomTuples(sizes[r], static_cast<unsigned>(r + 50), 1000);
            auto ctx = rels[r].createContext();
            for (const auto& t : tuples) {
                rels[r].insert(t, ctx);
            }
            EXPECT_TRUE(relationHolds(rels[r], std::set<t_tuple>(tuples.begin(), tuples.end())));
        }
    }
}

TEST(BulkInsert, ClearParallel) {
#ifdef _OPENMP
    omp_set_num_threads(8);
#endif
    // a big tree cleared outside of a parallel region opens its own region; small trees do not
    for (std::size_t n : {0, 1, 100, 300000, 1000000}) {
        btree_set<t_tuple, Rel::t_comparator_0> set;
        auto tuples = randomTuples(n, static_cast<unsigned>(n + 5), 100000);
        btree_set<t_tuple, Rel::t_comparator_0>::operation_hints h;
        for (const auto& t : tuples) {
            set.insert(t, h);
        }
        set.clearParallel();
        EXPECT_TRUE(set.empty());
        EXPECT_EQ(set.size(), 0);
        for (const auto& t : tuples) {
            set.insert(t);
        }
        EXPECT_EQ(set.size(), std::set<t_tuple>(tuples.begin(), tuples.end()).size());
    }
}

namespace {
/** A comparator with a radix sort key: order (2, 0[, 1]) over signed columns. */
template <std::size_t N>
struct KeyCmp : Cmp<2, 0, 1, N> {
    static constexpr bool has_sort_key = true;
    using sort_key_type = unsigned __int128;
    static sort_key_type sort_key(const t_tuple& t) {
        sort_key_type k = 0;
        for (std::size_t i = 0; i < N; i++) {
            k = (k << 32) | (static_cast<std::uint32_t>(t[Cmp<2, 0, 1, N>::order[i]]) ^ 0x80000000u);
        }
        return k;
    }
};
}  // namespace

TEST(BulkInsert, RadixSort) {
    for (std::size_t n : {0, 1, 255, 256, 1000, 100000}) {
        std::mt19937 gen(static_cast<unsigned>(n));
        std::uniform_int_distribution<RamDomain> dist(-70000, 70000);
        std::vector<t_tuple> v(n);
        for (auto& t : v) {
            t = t_tuple{{dist(gen), dist(gen) % 7, dist(gen)}};
        }
        auto full = v;
        bulk::detail::sortRun(full, KeyCmp<3>());
        EXPECT_TRUE(std::is_sorted(full.begin(), full.end(), [](auto& a, auto& b) { return KeyCmp<3>().less(a, b); }));
        auto part = v;
        bulk::detail::sortRun(part, KeyCmp<1>());
        EXPECT_TRUE(std::is_sorted(part.begin(), part.end(), [](auto& a, auto& b) { return KeyCmp<1>().less(a, b); }));
        auto a = v;
        std::sort(a.begin(), a.end());
        std::sort(full.begin(), full.end());
        std::sort(part.begin(), part.end());
        EXPECT_TRUE(full == a);
        EXPECT_TRUE(part == a);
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

TEST(DupFilter, RecentTableBacksOffAndStaysExact) {
    dup::RecentTable<t_tuple> rt;
    const unsigned bits = 12;
    // all-distinct pushes: no drops, so the lane backs off after its first probe window
    RamDomain next = 0;
    for (int i = 0; i < 4096; i++) {
        EXPECT_FALSE(rt.seen(t_tuple{{next, 0, 0}}, bits));
        next++;
    }
    EXPECT_FALSE(rt.seen(t_tuple{{next++, 0, 0}}, bits));
    EXPECT_TRUE(rt.backedOff());
    // while backed off, nothing is dropped, not even a repeat
    EXPECT_FALSE(rt.seen(t_tuple{{next - 1, 0, 0}}, bits));
    // run out the back-off (65536 pushes), then a repeat-heavy window keeps the table on
    for (int i = 0; i < 65536; i++) {
        rt.seen(t_tuple{{next++, 1, 0}}, bits);
    }
    EXPECT_FALSE(rt.backedOff());
    rt.reset();
    std::size_t drops = 0;
    for (int i = 0; i < 4096; i++) {
        // pairs of equal pushes: every second one is a repeat in the same epoch
        if (rt.seen(t_tuple{{i / 2, 2, 0}}, bits)) {
            drops++;
            EXPECT_EQ(i % 2, 1);
        }
    }
    EXPECT_EQ(drops, 2048u);
    EXPECT_FALSE(rt.seen(t_tuple{{100000, 2, 0}}, bits));
    EXPECT_FALSE(rt.backedOff());
    // a flush empties it: an earlier tuple is not a repeat any more
    rt.reset();
    EXPECT_FALSE(rt.seen(t_tuple{{0, 2, 0}}, bits));
}

}  // namespace test
}  // namespace souffle
