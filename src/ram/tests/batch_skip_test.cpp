/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026 The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file batch_skip_test.cpp
 *
 * Detection of batch-skip rule versions (ram/utility/BatchSkip.h) on RAM
 * queries built by hand in the shape the semi-naive translation produces for
 *
 *   H(hctx, value, toCtx, to) :-
 *       P(hctx, value, fromCtx, from), E(toCtx, to, fromCtx, from, allowedType),
 *       VT(value, type), Sub(type, allowedType).
 *
 ***********************************************************************/

#include "tests/test.h"

#include "ram/AutoIncrement.h"
#include "ram/Conjunction.h"
#include "ram/Constraint.h"
#include "ram/EmptinessCheck.h"
#include "ram/ExistenceCheck.h"
#include "ram/Expression.h"
#include "ram/Filter.h"
#include "ram/IndexScan.h"
#include "ram/Insert.h"
#include "ram/Negation.h"
#include "ram/ParallelScan.h"
#include "ram/Query.h"
#include "ram/Scan.h"
#include "ram/TupleElement.h"
#include "ram/UndefValue.h"
#include "ram/utility/BatchSkip.h"
#include "souffle/BinaryConstraintOps.h"
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace souffle::ram::test {

namespace {

using batchskip::analyse;

std::size_t arity(const std::string& name) {
    static const std::map<std::string, std::size_t> a = {{"P", 4}, {"@delta_P", 4}, {"E", 5}, {"@delta_E", 5},
            {"VT", 2}, {"@delta_VT", 2}, {"Sub", 2}, {"H", 4}, {"@new_H", 4}, {"@delta_H", 4}};
    return a.at(name);
}

Own<Expression> te(std::size_t t, std::size_t c) {
    return mk<TupleElement>(t, c);
}

template <typename... Es>
VecOwn<Expression> vals(Own<Expression> first, Es&&... rest) {
    VecOwn<Expression> v;
    v.push_back(std::move(first));
    (v.push_back(std::move(rest)), ...);
    return v;
}

/** pattern of the given arity binding col -> expression, other columns undefined */
RamPattern pattern(std::size_t ar, std::map<std::size_t, std::function<Own<Expression>()>> bound) {
    RamPattern p;
    for (std::size_t c = 0; c < ar; c++) {
        if (bound.count(c)) {
            p.first.push_back(bound[c]());
            p.second.push_back(bound[c]());
        } else {
            p.first.push_back(mk<UndefValue>());
            p.second.push_back(mk<UndefValue>());
        }
    }
    return p;
}

Own<Condition> conj(Own<Condition> a, Own<Condition> b) {
    return mk<Conjunction>(std::move(a), std::move(b));
}

Own<Condition> notIn(const std::string& rel, VecOwn<Expression> v) {
    return mk<Negation>(mk<ExistenceCheck>(rel, std::move(v)));
}

/**
 * Version 1 of the rule: outer @delta_P (t0), inner E (t1) on E.2 = t0.2, E.3 = t0.3, then VT (t2).
 * insertValue(i) gives the head value at position i; extra is AND-ed into the first filter.
 */
Own<Query> version1(std::function<VecOwn<Expression>()> head = nullptr, Own<Condition> extra = nullptr,
        const std::string& insertRel = "@new_H", const std::string& outerRel = "@delta_P") {
    if (!head) {
        head = [] { return vals(te(0, 0), te(0, 1), te(1, 0), te(1, 1)); };
    }
    auto ins = mk<Insert>(insertRel, head());
    auto f2 = mk<Filter>(conj(mk<ExistenceCheck>("Sub", vals(te(2, 1), te(1, 4))),
                                 notIn("@delta_VT", vals(te(0, 1), te(2, 1)))),
            std::move(ins));
    auto vt = mk<IndexScan>("VT", 2, pattern(2, {{0, [] { return te(0, 1); }}}), std::move(f2));
    Own<Condition> c1 = conj(notIn("H", vals(te(0, 0), te(0, 1), te(1, 0), te(1, 1))),
            notIn("@delta_E", vals(te(1, 0), te(1, 1), te(0, 2), te(0, 3), te(1, 4))));
    if (extra) {
        c1 = conj(std::move(c1), std::move(extra));
    }
    auto f1 = mk<Filter>(std::move(c1), std::move(vt));
    auto e = mk<IndexScan>("E", 1,
            pattern(5, {{2, [] { return te(0, 2); }}, {3, [] { return te(0, 3); }}}), std::move(f1));
    auto outer = mk<ParallelScan>(outerRel, 0, std::move(e));
    auto top = mk<Filter>(mk<Negation>(mk<EmptinessCheck>(outerRel)), std::move(outer));
    return mk<Query>(std::move(top));
}

/** Version 2: outer @delta_E (t0), inner P (t1) on P.2 = t0.2, P.3 = t0.3. */
Own<Query> version2() {
    auto ins = mk<Insert>("@new_H", vals(te(1, 0), te(1, 1), te(0, 0), te(0, 1)));
    auto f2 = mk<Filter>(conj(mk<ExistenceCheck>("Sub", vals(te(2, 1), te(0, 4))),
                                 notIn("@delta_VT", vals(te(1, 1), te(2, 1)))),
            std::move(ins));
    auto vt = mk<IndexScan>("VT", 2, pattern(2, {{0, [] { return te(1, 1); }}}), std::move(f2));
    auto f1 = mk<Filter>(notIn("H", vals(te(1, 0), te(1, 1), te(0, 0), te(0, 1))), std::move(vt));
    auto p = mk<IndexScan>("P", 1,
            pattern(4, {{2, [] { return te(0, 2); }}, {3, [] { return te(0, 3); }}}), std::move(f1));
    auto outer = mk<ParallelScan>("@delta_E", 0, std::move(p));
    return mk<Query>(std::move(outer));
}

std::vector<std::size_t> V(std::initializer_list<std::size_t> l) {
    return std::vector<std::size_t>(l);
}

}  // namespace

TEST(BatchSkip, PayloadOuter) {
    std::string why;
    auto q = version1();
    auto m = analyse(*q, arity, why);
    ASSERT_TRUE(m.has_value());
    EXPECT_TRUE(m->outerIsPayload);
    EXPECT_EQ(m->payloadRel, "@delta_P");
    EXPECT_EQ(m->edgeRel, "E");
    EXPECT_EQ(m->payloadRoute, V({2, 3}));
    EXPECT_EQ(m->edgeRoute, V({2, 3}));
    EXPECT_EQ(m->payloadCols, V({0, 1}));
    EXPECT_EQ(m->keyCols, V({0, 1, 4}));  // head columns and allowedType (read by Sub)
    EXPECT_EQ(m->innerGates.size(), 1);   // the semi-naive exclusion !@delta_E(..)
    EXPECT_EQ(m->headRel, "@new_H");
}

TEST(BatchSkip, EdgeOuter) {
    std::string why;
    auto q = version2();
    auto m = analyse(*q, arity, why);
    ASSERT_TRUE(m.has_value());
    EXPECT_FALSE(m->outerIsPayload);
    EXPECT_EQ(m->payloadRel, "P");
    EXPECT_EQ(m->edgeRel, "@delta_E");
    EXPECT_EQ(m->payloadRoute, V({2, 3}));
    EXPECT_EQ(m->edgeRoute, V({2, 3}));
    EXPECT_EQ(m->payloadCols, V({0, 1}));
    EXPECT_EQ(m->keyCols, V({0, 1, 4}));
    EXPECT_TRUE(m->innerGates.empty());
}

TEST(BatchSkip, RefuseRouteInHead) {
    std::string why;
    auto q = version1([] { return vals(te(0, 0), te(0, 1), te(1, 0), te(0, 2)); });
    EXPECT_FALSE(analyse(*q, arity, why).has_value());
    EXPECT_EQ(why, "route column read outside a gate");
}

TEST(BatchSkip, RefuseRouteWithPayload) {
    std::string why;
    auto q = version1(nullptr, mk<Constraint>(BinaryConstraintOp::NE, te(0, 2), te(0, 1)));
    EXPECT_FALSE(analyse(*q, arity, why).has_value());
    EXPECT_EQ(why, "condition reads both route and payload");
}

TEST(BatchSkip, GateOnRouteAndEdgeIsFine) {
    std::string why;
    auto q = version1(nullptr, mk<Constraint>(BinaryConstraintOp::NE, te(0, 2), te(1, 4)));
    auto m = analyse(*q, arity, why);
    ASSERT_TRUE(m.has_value());
    EXPECT_EQ(m->innerGates.size(), 2);
}

TEST(BatchSkip, RefuseAutoIncrement) {
    std::string why;
    auto q = version1([] { return vals(te(0, 0), mk<AutoIncrement>(), te(1, 0), te(1, 1)); });
    EXPECT_FALSE(analyse(*q, arity, why).has_value());
    EXPECT_EQ(why, "impure or unsupported node");
}

TEST(BatchSkip, RefusePositiveDeltaRead) {
    std::string why;
    auto q = version1(nullptr, mk<ExistenceCheck>("@delta_VT", vals(te(0, 1), te(1, 4))));
    EXPECT_FALSE(analyse(*q, arity, why).has_value());
}

TEST(BatchSkip, RefuseSecondOccurrence) {
    std::string why;
    auto q = version1(nullptr, mk<ExistenceCheck>("P", vals(te(0, 0), te(0, 1), te(1, 0), te(1, 1))));
    EXPECT_FALSE(analyse(*q, arity, why).has_value());
    EXPECT_EQ(why.rfind("second positive occurrence", 0), 0);
}

TEST(BatchSkip, NegatedSecondOccurrenceIsFine) {
    std::string why;
    auto q = version1(nullptr, notIn("P", vals(te(1, 0), te(1, 1), te(0, 0), te(0, 1))));
    EXPECT_TRUE(analyse(*q, arity, why).has_value());
}

TEST(BatchSkip, RefuseOutsideLoop) {
    std::string why;
    auto q = version1(nullptr, nullptr, "H");
    EXPECT_FALSE(analyse(*q, arity, why).has_value());
}

TEST(BatchSkip, RefuseNonDeltaOuter) {
    std::string why;
    auto q = version1(nullptr, nullptr, "@new_H", "P");
    EXPECT_FALSE(analyse(*q, arity, why).has_value());
    EXPECT_EQ(why, "outer scan is not over a delta relation");
}

TEST(BatchSkip, RolesFromHeadOrder) {
    // head starts with E's columns: E becomes the payload atom and P the edge atom; then the
    // exclusion !@delta_E(..) reads payload and route together, so this version is refused
    std::string why;
    auto q = version1([] { return vals(te(1, 0), te(1, 1), te(0, 0), te(0, 1)); });
    EXPECT_FALSE(analyse(*q, arity, why).has_value());
    EXPECT_EQ(why, "condition reads both route and payload");
}

}  // namespace souffle::ram::test
