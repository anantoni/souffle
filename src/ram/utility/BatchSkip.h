/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026 The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file BatchSkip.h
 *
 * Detection of rule versions where a whole "push" of a payload set into a
 * target can be skipped when the same set was already pushed into the same
 * target (see docs/batch-skip.md for the soundness argument).
 *
 * The query must have this shape (t0, t1 are the first two tuple ids):
 *
 *   [IF top-level conditions without tuple references]
 *   FOR t0 IN D                         -- D is a delta relation
 *     [IF conditions on t0]
 *     FOR t1 IN X ON INDEX c1 = t0.o1, .., cn = t0.on [, other cols = constants]
 *       rest                            -- ends in exactly one plain INSERT
 *
 * One of t0 / t1 is the payload atom P, the other the edge atom E. The route
 * is the set of columns joined by the index pattern. The payload columns are
 * P's other columns, the key columns are E's other columns that the rest reads.
 *
 * Conditions:
 *  - route columns are read only by "gate" conjuncts: conjuncts of the filters
 *    directly between or directly below the two scans that read no payload
 *    column. Gates are evaluated once per (edge, set) activation.
 *  - every other node reads route columns of neither atom;
 *  - no positive read of a delta or new relation besides t0 (negated existence
 *    checks on delta relations are allowed: they are semi-naive exclusions);
 *  - only pure nodes: no autoinc, user-defined functors or aggregators,
 *    subroutine arguments/returns, erase, guarded insert, break, relation size;
 *  - P is the atom whose non-route column appears first in the head; E must
 *    have no head column before it. If neither atom has a head column, refuse.
 *
 ***********************************************************************/

#pragma once

#include "ram/Condition.h"
#include "ram/IndexOperation.h"
#include "ram/Query.h"
#include "ram/TupleOperation.h"
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace souffle::ram::batchskip {

struct Match {
    /** outer scan (tuple 0) over a delta relation, and inner index scan (tuple 1) */
    const TupleOperation* outer = nullptr;
    const IndexOperation* inner = nullptr;

    /** true: t0 is the payload atom P (groups of t0 by route); false: t0 is the edge atom E */
    bool outerIsPayload = false;

    std::string payloadRel;
    std::string edgeRel;
    std::size_t payloadArity = 0;
    std::size_t edgeArity = 0;

    /** route columns, pairwise joined: payloadRoute[i] of P equals edgeRoute[i] of E */
    std::vector<std::size_t> payloadRoute;
    std::vector<std::size_t> edgeRoute;

    /** P columns outside the route (the payload set view) */
    std::vector<std::size_t> payloadCols;

    /** E columns outside the route that non-gate code reads (the target key) */
    std::vector<std::size_t> keyCols;

    /** gate conjuncts (no payload reads): between the scans, and directly below the inner scan */
    std::vector<const Condition*> betweenGates;
    std::vector<const Condition*> innerGates;

    /** element-level conjuncts between the scans (only when t0 is P) */
    std::vector<const Condition*> betweenElement;

    /** head relation (target of the single insert) */
    std::string headRel;
};

/**
 * Decide whether a query qualifies. arityOf returns the arity of a relation.
 * On refusal returns nullopt and sets why.
 */
std::optional<Match> analyse(const Query& query, const std::function<std::size_t(const std::string&)>& arityOf,
        std::string& why);

/** Relation name prefixes used by semi-naive evaluation. */
bool isDeltaRelation(const std::string& name);
bool isNewRelation(const std::string& name);

}  // namespace souffle::ram::batchskip
