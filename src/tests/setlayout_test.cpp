/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file setlayout_test.cpp
 *
 * Tests of the set-layout relation (SetLayout.h) against std::set: inserts and
 * round merges with freezing, interning and demotion; contains, every search mask,
 * full scans, partitions and parallel reads; the internal invariants (check()).
 *
 ***********************************************************************/

#include "tests/test.h"

#include "souffle/RamTypes.h"
#include "souffle/datastructure/SetLayout.h"
#include <algorithm>
#include <random>
#include <set>
#include <string>
#include <vector>
#ifdef _OPENMP
#include <omp.h>
#endif

namespace souffle {
namespace test {

namespace {

using t_tuple = Tuple<RamDomain, 4>;
using Rel = SetLayoutRelation<4>;

/** All 16 search masks over 4 columns, as signature strings ("0101" binds columns 1 and 3). */
std::vector<std::string> allMasks() {
    std::vector<std::string> res;
    for (int m = 0; m < 16; m++) {
        std::string s;
        for (int c = 0; c < 4; c++) s += ((m >> c) & 1) ? '1' : '0';
        res.push_back(s);
    }
    return res;
}

std::set<t_tuple> collect(const Rel::Range& r) {
    std::set<t_tuple> res;
    std::size_t n = 0;
    for (const auto& t : r) {
        res.insert(t);
        n++;
    }
    // no duplicates
    if (n != res.size()) res.insert(t_tuple{{-1, -1, -1, -1}});
    return res;
}

std::set<t_tuple> brute(const std::set<t_tuple>& all, const std::string& mask, const t_tuple& q) {
    std::set<t_tuple> res;
    for (const auto& t : all) {
        bool ok = true;
        for (int c = 0; c < 4; c++) {
            if (mask[c] == '1' && t[c] != q[c]) ok = false;
        }
        if (ok) res.insert(t);
    }
    return res;
}

/**
 * VarPointsTo-like data: key (ctx, var) = columns 2, 3; element (hctx, value) = columns 0, 1.
 * Keys of the same "class" get the same sets, so interning has work to do.
 */
t_tuple gen(std::mt19937& rng, int round) {
    int var = rng() % 120;
    int ctx = rng() % 3;
    int cls = var % 7;
    int value = (cls * 5 + rng() % (3 + round)) % 40;
    int hctx = rng() % 2;
    return t_tuple{{hctx, value, ctx, var}};
}

std::string verify(const Rel& rel, const std::set<t_tuple>& expected, std::mt19937& rng) {
    if (rel.size() != expected.size()) return "size";
    std::string c = rel.check();
    if (!c.empty()) return "check: " + c;
    if (collect(rel.scan()) != expected) return "scan";
    // begin/end and partition
    std::set<t_tuple> viaBegin(rel.begin(), rel.end());
    if (viaBegin != expected) return "begin/end";
    std::set<t_tuple> viaPart;
    for (const auto& p : rel.partition()) {
        for (const auto& t : p) viaPart.insert(t);
    }
    if (viaPart != expected) return "partition";
    // probes: present tuples and random ones
    std::vector<t_tuple> probes(expected.begin(), expected.end());
    std::shuffle(probes.begin(), probes.end(), rng);
    if (probes.size() > 60) probes.resize(60);
    for (int i = 0; i < 40; i++) probes.push_back(gen(rng, 3));
    auto masks = allMasks();
    for (const auto& q : probes) {
        if (rel.contains(q) != (expected.count(q) > 0)) return "contains";
        for (std::size_t m = 0; m < masks.size(); m++) {
            auto r = rel.range(m, q);
            auto want = brute(expected, masks[m], q);
            if (collect(r) != want) return "range " + masks[m];
            if (r.empty() != want.empty()) return "empty " + masks[m];
            std::set<t_tuple> parts;
            for (const auto& p : r.partition(3)) {
                for (const auto& t : p) parts.insert(t);
            }
            if (parts != want) return "range partition " + masks[m];
        }
    }
    return "";
}

}  // namespace

TEST(SetLayout, RoundsAgainstStdSet) {
#ifdef _OPENMP
    omp_set_num_threads(8);
#endif
    std::size_t freedTotal = 0;
    for (auto policy : {Rel::Policy::Fixed, Rel::Policy::Sticky, Rel::Policy::Double})
    for (std::size_t parMin : {100000, 0})
    for (std::size_t bulkMin : {0, 1})
    for (std::size_t age : {0, 1, 2, 5})
    for (int fill : {0, 1}) {  // 1: the start is one fillFrozen() (the adaptive switch), few misses kept
        std::mt19937 rng(static_cast<unsigned>(age + 7));
        Rel rel("test", {2, 3}, allMasks());
        rel.setAge(age);
        rel.setPolicy(policy);
        rel.setParMin(parMin);  // 0: every merge runs in parallel
        rel.setBulkMin(bulkMin);  // 1: new keys/elements and promotions by the parallel bulk paths
        rel.setCountMin(bulkMin == 1 ? 0 : 65536);  // 0: parallel merges bucket by slot (counting sort)
        rel.setStaleMin(age == 1 ? 0 : 65536);  // age 1: compact the reverse lists eagerly
        std::set<t_tuple> expected;
        if (fill) {
            rel.setMissCap(7);  // the rescan path whenever the merge runs in parallel
            std::vector<t_tuple> start;
            for (int i = 0; i < 300; i++) start.push_back(gen(rng, 0));
            std::vector<t_tuple> more;
            for (int i = 0; i < 40; i++) more.push_back(gen(rng, 1));
            expected.insert(start.begin(), start.end());
            expected.insert(more.begin(), more.end());
            rel.fillFrozen(start, more);
            EXPECT_EQ(rel.youngKeyCount(), 0u);  // every key frozen at once
        } else {
            // a non-recursive start: single inserts
            for (int i = 0; i < 300; i++) {
                auto t = gen(rng, 0);
                bool fresh = expected.insert(t).second;
                EXPECT_EQ(rel.insert(t), fresh);
            }
            rel.endRound();
        }
        EXPECT_EQ(verify(rel, expected, rng), "");
        for (int round = 1; round < 14; round++) {
            std::vector<t_tuple> batch;
            int n = round < 8 ? 200 : 15;  // the last rounds change few keys
            for (int i = 0; i < n; i++) batch.push_back(gen(rng, round));
            // duplicates within the batch and of tuples already present
            for (int i = 0; i < 10 && !expected.empty(); i++) batch.push_back(*expected.begin());
            expected.insert(batch.begin(), batch.end());
            rel.mergeFrom(batch);
            EXPECT_EQ(verify(rel, expected, rng), "");
            // single inserts between rounds, also into frozen keys (demotion)
            for (int i = 0; i < 5; i++) {
                auto t = gen(rng, round + 2);
                bool fresh = expected.insert(t).second;
                EXPECT_EQ(rel.insert(t), fresh);
            }
            EXPECT_EQ(verify(rel, expected, rng), "");
        }
        auto sn = rel.snapshot();
        if (age <= 2 && policy == Rel::Policy::Fixed) {
            // keys froze, and identical sets were shared
            EXPECT_LT(0u, sn.oldKeys);
            EXPECT_LT(sn.liveSets, sn.oldKeys);
            EXPECT_LT(0u, rel.getStats().demotions);
        }
        // fingerprints: keys with equal sets have equal fingerprints
        for (const auto& t : expected) {
            RamDomain k1[2] = {t[2], t[3]};
            for (const auto& u : expected) {
                RamDomain k2[2] = {u[2], u[3]};
                auto s1 = collect(rel.range(12, t));  // "0011": key (ctx, var) bound
                auto s2 = collect(rel.range(12, u));
                std::set<std::pair<RamDomain, RamDomain>> e1, e2;
                for (auto& x : s1) e1.insert({x[0], x[1]});
                for (auto& x : s2) e2.insert({x[0], x[1]});
                if (e1 == e2) {
                    EXPECT_EQ(rel.keyFingerprint(k1), rel.keyFingerprint(k2));
                }
                break;
            }
        }
        freedTotal += rel.getStats().setsFreed;
        rel.purge();
        EXPECT_EQ(rel.size(), 0u);
        EXPECT_TRUE(rel.empty());
        EXPECT_EQ(rel.check(), "");
        EXPECT_TRUE(rel.scan().empty());
    }
    // dead frozen sets were freed somewhere
    EXPECT_LT(0u, freedTotal);
}

TEST(SetLayout, ParallelReads) {
    std::mt19937 rng(11);
    Rel rel("par", {2, 3}, allMasks());
    rel.setAge(1);
    rel.setParMin(0);
    std::set<t_tuple> expected;
    for (int round = 0; round < 10; round++) {
        std::vector<t_tuple> batch;
        for (int i = 0; i < 2000; i++) batch.push_back(gen(rng, round));
        expected.insert(batch.begin(), batch.end());
        rel.mergeFrom(batch);
    }
    std::vector<t_tuple> probes(expected.begin(), expected.end());
    auto masks = allMasks();
    std::vector<std::size_t> want(probes.size());
    for (std::size_t i = 0; i < probes.size(); i++) want[i] = brute(expected, masks[2], probes[i]).size();
    std::size_t bad = 0;
#pragma omp parallel for reduction(+ : bad) num_threads(8)
    for (std::size_t i = 0; i < probes.size(); i++) {
        std::size_t n = 0;
        for (const auto& t : rel.range(2, probes[i])) {  // "0100": value bound (reverse index)
            (void)t;
            n++;
        }
        if (n != want[i] || !rel.contains(probes[i])) bad++;
    }
    EXPECT_EQ(bad, 0u);
    // parallel single inserts (mutex) give the same relation as a sequential merge
    Rel rel2("par2", {2, 3}, allMasks());
    std::vector<t_tuple> all(expected.begin(), expected.end());
#pragma omp parallel for num_threads(8)
    for (std::size_t i = 0; i < all.size(); i++) {
        rel2.insert(all[i]);
        rel2.insert(all[all.size() - 1 - i]);
    }
    rel2.endRound();
    EXPECT_EQ(rel2.size(), expected.size());
    EXPECT_EQ(rel2.check(), "");
    EXPECT_TRUE(std::set<t_tuple>(rel2.begin(), rel2.end()) == expected);
}

}  // namespace test
}  // namespace souffle
