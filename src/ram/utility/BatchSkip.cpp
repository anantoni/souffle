/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026 The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file BatchSkip.cpp
 *
 ***********************************************************************/

#include "ram/utility/BatchSkip.h"
#include "ram/AbstractAggregate.h"
#include "ram/AutoIncrement.h"
#include "ram/SubroutineArgument.h"
#include "ram/UserDefinedOperator.h"
#include "ram/Variable.h"
#include "ram/True.h"
#include "ram/False.h"
#include "ram/Constraint.h"
#include "ram/Conjunction.h"
#include "ram/EmptinessCheck.h"
#include "ram/ExistenceCheck.h"
#include "ram/Filter.h"
#include "ram/IndexScan.h"
#include "ram/Insert.h"
#include "ram/Negation.h"
#include "ram/Node.h"
#include "ram/ParallelScan.h"
#include "ram/RelationOperation.h"
#include "ram/Scan.h"
#include "ram/TupleElement.h"
#include "ram/UserDefinedAggregator.h"
#include "ram/utility/Utils.h"
#include "ram/utility/Visitor.h"
#include <algorithm>
#include <set>
#include <utility>

namespace souffle::ram::batchskip {

bool isDeltaRelation(const std::string& name) {
    return name.rfind("@delta_", 0) == 0;
}

bool isNewRelation(const std::string& name) {
    return name.rfind("@new_", 0) == 0;
}

namespace {

using Ref = std::pair<std::size_t, std::size_t>;  // (tuple id, column)

void flattenConjunction(const Condition& cond, std::vector<const Condition*>& out) {
    if (const auto* conj = as<Conjunction>(cond)) {
        flattenConjunction(conj->getLHS(), out);
        flattenConjunction(conj->getRHS(), out);
    } else {
        out.push_back(&cond);
    }
}

std::set<Ref> refsOf(const Node& node) {
    std::set<Ref> refs;
    visit(node, [&](const TupleElement& te) { refs.insert({te.getTupleId(), te.getElement()}); });
    return refs;
}

std::string baseName(const std::string& name) {
    for (const char* prefix : {"@delta_", "@new_"}) {
        const std::string p(prefix);
        if (name.rfind(p, 0) == 0) {
            return name.substr(p.size());
        }
    }
    return name;
}

/**
 * All nodes in root must be pure. They must not read delta/new relations positively (negated existence
 * checks are semi-naive exclusions), nor read the relations in `forbidden` (by base name) positively.
 */
bool checkNodes(const Node& root, std::string& why, const std::set<std::string>& forbidden = {}) {
    std::set<const Node*> negatedChecks;
    visit(root, [&](const Negation& neg) { negatedChecks.insert(&neg.getOperand()); });
    bool ok = true;
    visit(root, [&](const Node& n) {
        if (!ok) {
            return;
        }
        switch (n.getKind()) {
            // operations
            case Node::NK_Filter:
            case Node::NK_Scan:
            case Node::NK_IndexScan:
            case Node::NK_IfExists:
            case Node::NK_IndexIfExists:
            case Node::NK_Aggregate:
            case Node::NK_IndexAggregate:
            case Node::NK_UnpackRecord:
            case Node::NK_NestedIntrinsicOperator:
            case Node::NK_Insert:
            // conditions
            case Node::NK_Conjunction:
            case Node::NK_Negation:
            case Node::NK_Constraint:
            case Node::NK_True:
            case Node::NK_False:
            case Node::NK_ExistenceCheck:
            case Node::NK_EmptinessCheck:
            // expressions
            case Node::NK_IntrinsicOperator:
            case Node::NK_FloatConstant:
            case Node::NK_SignedConstant:
            case Node::NK_UnsignedConstant:
            case Node::NK_StringConstant:
            case Node::NK_PackRecord:
            case Node::NK_TupleElement:
            case Node::NK_UndefValue: break;
            default:
                ok = false;
                why = "impure or unsupported node";
                return;
        }
        if (const auto* agg = dynamic_cast<const AbstractAggregate*>(&n)) {
            if (dynamic_cast<const UserDefinedAggregator*>(&agg->getAggregator()) != nullptr) {
                ok = false;
                why = "user-defined aggregator";
                return;
            }
        }
        std::string rel;
        bool negated = false;
        if (const auto* op = as<RelationOperation>(n)) {
            rel = op->getRelation();
        } else if (const auto* ex = as<ExistenceCheck>(n)) {
            rel = ex->getRelation();
            negated = negatedChecks.count(&n) > 0;
        } else if (const auto* em = as<EmptinessCheck>(n)) {
            rel = em->getRelation();
        }
        if (!rel.empty() && (isDeltaRelation(rel) || isNewRelation(rel)) && !negated) {
            ok = false;
            why = "positive read of a delta/new relation besides the outer scan: " + rel;
        } else if (!rel.empty() && !negated && forbidden.count(baseName(rel)) > 0) {
            ok = false;
            why = "second positive occurrence of the payload or edge relation: " + rel;
        }
    });
    return ok;
}

}  // namespace

std::optional<Match> analyse(const Query& query, const std::function<std::size_t(const std::string&)>& arityOf,
        std::string& why) {
    Match m;
    const Operation* op = &query.getOperation();

    // top-level filter: no tuple references, pure
    if (const auto* top = as<Filter>(op)) {
        if (!refsOf(top->getCondition()).empty()) {
            why = "top filter reads tuples";
            return std::nullopt;
        }
        bool ok = true;
        visit(top->getCondition(), [&](const Node& n) {
            if (isA<AutoIncrement>(n) || isA<UserDefinedOperator>(n) || isA<SubroutineArgument>(n) ||
                    isA<Variable>(n)) {
                ok = false;
            }
        });
        if (!ok) {
            why = "impure top filter";
            return std::nullopt;
        }
        op = &top->getOperation();
    }

    // outer scan over a delta relation, tuple 0
    if (op->getKind() != Node::NK_Scan && op->getKind() != Node::NK_ParallelScan) {
        why = "outer operation is not a scan";
        return std::nullopt;
    }
    const auto* outer = as<TupleOperation>(op);
    const auto& outerRel = as<RelationOperation>(op)->getRelation();
    if (outer->getTupleId() != 0 || !isDeltaRelation(outerRel)) {
        why = "outer scan is not over a delta relation";
        return std::nullopt;
    }

    // filters between outer and inner
    std::vector<const Condition*> between;
    const Operation* cur = &outer->getOperation();
    while (const auto* f = as<Filter>(cur)) {
        flattenConjunction(f->getCondition(), between);
        cur = &f->getOperation();
    }
    if (cur->getKind() != Node::NK_IndexScan) {
        why = "inner operation is not an index scan";
        return std::nullopt;
    }
    const auto* inner = as<IndexScan>(cur);
    const auto& innerRel = inner->getRelation();
    if (inner->getTupleId() != 1) {
        why = "inner tuple id is not 1";
        return std::nullopt;
    }
    if (isDeltaRelation(innerRel) || isNewRelation(innerRel)) {
        why = "inner scan reads a delta/new relation";
        return std::nullopt;
    }
    if (innerRel == outerRel) {
        why = "inner and outer relation are the same";
        return std::nullopt;
    }
    const std::size_t outerArity = arityOf(outerRel);
    const std::size_t innerArity = arityOf(innerRel);

    // route from the inner index pattern: inner column c = t0.o, or a constant
    std::vector<std::size_t> outerRoute;
    std::vector<std::size_t> innerRoute;
    std::set<std::size_t> innerConstCols;
    {
        auto pattern = inner->getRangePattern();
        for (std::size_t c = 0; c < pattern.first.size(); c++) {
            const Expression* lo = pattern.first[c];
            const Expression* hi = pattern.second[c];
            const bool loU = isUndefValue(lo);
            const bool hiU = isUndefValue(hi);
            if (loU && hiU) {
                continue;
            }
            if (loU || hiU || !(*lo == *hi)) {
                why = "inner index pattern has an inequality range";
                return std::nullopt;
            }
            if (const auto* te = as<TupleElement>(lo)) {
                if (te->getTupleId() != 0) {
                    why = "inner index pattern reads a tuple other than t0";
                    return std::nullopt;
                }
                if (std::find(outerRoute.begin(), outerRoute.end(), te->getElement()) != outerRoute.end()) {
                    why = "outer column joined twice";
                    return std::nullopt;
                }
                outerRoute.push_back(te->getElement());
                innerRoute.push_back(c);
            } else {
                if (!refsOf(*lo).empty() || !checkNodes(*lo, why)) {
                    why = "inner index pattern has a non-constant, non-t0 expression";
                    return std::nullopt;
                }
                innerConstCols.insert(c);
            }
        }
    }
    if (outerRoute.empty()) {
        why = "no join between the two scans";
        return std::nullopt;
    }

    const Operation& rest = inner->getOperation();

    // exactly one plain insert in rest; choose roles from the head
    std::vector<const Insert*> inserts;
    visit(rest, [&](const Insert& ins) { inserts.push_back(&ins); });
    if (inserts.size() != 1 || inserts[0]->getKind() != Node::NK_Insert) {
        why = "not exactly one plain insert";
        return std::nullopt;
    }
    const Insert& ins = *inserts[0];
    if (!isNewRelation(ins.getRelation())) {
        why = "insert target is not a new relation (rule not in a semi-naive loop)";
        return std::nullopt;
    }

    auto isRoute = [&](std::size_t tid, std::size_t col) {
        const auto& r = tid == 0 ? outerRoute : innerRoute;
        return std::find(r.begin(), r.end(), col) != r.end();
    };

    std::size_t firstHead[2] = {SIZE_MAX, SIZE_MAX};
    {
        auto values = ins.getValues();
        for (std::size_t i = 0; i < values.size(); i++) {
            for (const auto& [tid, col] : refsOf(*values[i])) {
                if (tid <= 1 && !isRoute(tid, col)) {
                    firstHead[tid] = std::min(firstHead[tid], i);
                }
            }
        }
    }
    if (firstHead[0] == SIZE_MAX && firstHead[1] == SIZE_MAX) {
        why = "neither atom contributes a head column";
        return std::nullopt;
    }
    const std::size_t pT = firstHead[0] <= firstHead[1] ? 0 : 1;
    const std::size_t eT = 1 - pT;
    m.outerIsPayload = (pT == 0);

    auto isPayloadRef = [&](const Ref& r) { return r.first == pT && !isRoute(pT, r.second); };
    auto isRouteRef = [&](const Ref& r) { return r.first <= 1 && isRoute(r.first, r.second); };

    // purity of every condition and of rest; P and E occur once (positively) in the rule
    const std::set<std::string> forbidden = {baseName(outerRel), baseName(innerRel)};
    for (const auto* c : between) {
        if (!checkNodes(*c, why, forbidden)) {
            return std::nullopt;
        }
    }
    if (!checkNodes(rest, why, forbidden)) {
        return std::nullopt;
    }

    // classify between-conjuncts (they read t0 only)
    for (const auto* c : between) {
        auto refs = refsOf(*c);
        bool pay = false;
        bool route = false;
        for (const auto& r : refs) {
            pay |= isPayloadRef(r);
            route |= isRouteRef(r);
        }
        if (!pay) {
            m.betweenGates.push_back(c);
        } else if (!route) {
            m.betweenElement.push_back(c);
        } else {
            why = "condition reads both route and payload";
            return std::nullopt;
        }
    }

    // leading filters below the inner scan: gates or element conditions
    std::set<std::size_t> keyCols;
    auto noteKeys = [&](const std::set<Ref>& refs) {
        for (const auto& r : refs) {
            if (r.first == eT && !isRoute(eT, r.second)) {
                keyCols.insert(r.second);
            }
        }
    };
    const Operation* body = &rest;
    while (const auto* f = as<Filter>(body)) {
        std::vector<const Condition*> conj;
        flattenConjunction(f->getCondition(), conj);
        for (const auto* c : conj) {
            auto refs = refsOf(*c);
            bool pay = false;
            bool route = false;
            for (const auto& r : refs) {
                pay |= isPayloadRef(r);
                route |= isRouteRef(r);
            }
            if (!pay) {
                m.innerGates.push_back(c);
            } else if (!route) {
                noteKeys(refs);
            } else {
                why = "condition reads both route and payload";
                return std::nullopt;
            }
        }
        body = &f->getOperation();
    }
    for (const auto* c : m.betweenElement) {
        noteKeys(refsOf(*c));
    }

    // the remaining body must not read route columns at all
    {
        auto refs = refsOf(*body);
        for (const auto& r : refs) {
            if (isRouteRef(r)) {
                why = "route column read outside a gate";
                return std::nullopt;
            }
        }
        noteKeys(refs);
    }

    const std::string& pRel = pT == 0 ? outerRel : innerRel;
    const std::string& eRel = pT == 0 ? innerRel : outerRel;
    m.outer = outer;
    m.inner = inner;
    m.payloadRel = pRel;
    m.edgeRel = eRel;
    m.payloadArity = pT == 0 ? outerArity : innerArity;
    m.edgeArity = pT == 0 ? innerArity : outerArity;
    m.payloadRoute = pT == 0 ? outerRoute : innerRoute;
    m.edgeRoute = pT == 0 ? innerRoute : outerRoute;
    for (std::size_t c = 0; c < m.payloadArity; c++) {
        if (!isRoute(pT, c)) {
            m.payloadCols.push_back(c);
        }
    }
    m.keyCols.assign(keyCols.begin(), keyCols.end());
    m.headRel = ins.getRelation();
    if (m.payloadCols.empty()) {
        why = "payload atom has no columns outside the route";
        return std::nullopt;
    }
    (void)innerConstCols;
    return m;
}

}  // namespace souffle::ram::batchskip
