/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file PlanChoice.h
 *
 * Run-time choice between the two plans of a semi-naive rule version (--autoplan, docs/autoplan.md)
 *
 ***********************************************************************/

#pragma once

#include "ram/Condition.h"
#include "ram/Node.h"
#include "souffle/utility/MiscUtil.h"
#include <cstddef>
#include <ostream>
#include <string>
#include <utility>

namespace souffle::ram {

/**
 * @class PlanChoice
 * @brief True when the delta-first plan of a rule version runs in this round
 *
 * A rule version compiled as two plans (the static plan and the delta-first plan) guards the
 * delta-first plan with PlanChoice and the static plan with its negation. Compiled programs ask
 * the version's chooser site (souffle/utility/AutoPlan.h), which picks the plan from measured
 * costs; |relation| <= limit is the static rule the chooser starts from. Every site number
 * belongs to exactly one rule version; both conditions of that version use the same number.
 *
 * The condition reads only the size of the delta relation, so it can be evaluated at the top
 * level of a query.
 */
class PlanChoice : public Condition {
public:
    PlanChoice(std::string rel, std::string outer, std::size_t limit, std::size_t site, std::string label)
            : Condition(NK_PlanChoice), relation(std::move(rel)), outer(std::move(outer)), limit(limit),
              site(site), label(std::move(label)) {}

    /** The delta relation whose size the choice reads */
    const std::string& getRelation() const {
        return relation;
    }

    /** The relation of the static plan's outermost loop (its size bounds the static plan's probes) */
    const std::string& getOuterRelation() const {
        return outer;
    }

    /** Static rule: the delta-first plan runs when |relation| <= limit */
    std::size_t getLimit() const {
        return limit;
    }

    /** Chooser site of the rule version */
    std::size_t getSite() const {
        return site;
    }

    /** Readable name of the rule version (for reports) */
    const std::string& getLabel() const {
        return label;
    }

    PlanChoice* cloning() const override {
        return new PlanChoice(relation, outer, limit, site, label);
    }

    static bool classof(const Node* n) {
        return n->getKind() == NK_PlanChoice;
    }

protected:
    void print(std::ostream& os) const override {
        os << "DELTA_FIRST_CHOSEN(" << relation << ", site " << site << ", static |" << relation
           << "| <= " << limit << ")";
    }

    bool equal(const Node& node) const override {
        const auto& other = asAssert<PlanChoice>(node);
        return relation == other.relation && outer == other.outer && limit == other.limit &&
               site == other.site;
    }

    const std::string relation;
    const std::string outer;
    const std::size_t limit;
    const std::size_t site;
    const std::string label;
};

}  // namespace souffle::ram
