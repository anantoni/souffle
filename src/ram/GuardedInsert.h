/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2020 The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file GuardedInsert.h
 *
 ***********************************************************************/

#pragma once

#include "ram/ExistenceCheck.h"
#include "ram/Insert.h"
#include "ram/utility/Utils.h"
#include "souffle/utility/MiscUtil.h"
#include <cassert>
#include <iosfwd>
#include <memory>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

namespace souffle::ram {

/**
 * @class GuardedInsert
 * @brief Insert a tuple into a relation if a condition holds.
 *
 * Choice-domain relations use it in one of two forms:
 *  - condition form: the condition is the negated existence checks of the functional
 *    dependencies (the key of the new tuple is in neither the new nor the full relation).
 *    The check and the insert are not atomic, so such a query runs serially.
 *  - claim form (getClaimKeys() not empty, the condition is true): the insert happens only if
 *    this insert is the first to add the key (the head values at the claim key columns) to the
 *    key set of the relation getClaimSet(). The key set holds the key of every tuple inserted
 *    into the relation by any of its rules, so it replaces both existence checks. Adding a key
 *    is atomic, so the query can run in parallel; which tuple of a key wins stays unspecified,
 *    as with the condition form.
 *
 * For example:
 * ~~~~~~~~~~~~~~~~~~~~~~~~~~~
 * FOR t0 IN A
 *   ...
 *     INSERT (t0.a, t0.b, t0.c) INTO @new_X IF (c1 /\ c2 /\ ..)
 * ~~~~~~~~~~~~~~~~~~~~~~~~~~~
 * Where c1, c2 are existenceCheck.
 */
class GuardedInsert : public Insert {
public:
    GuardedInsert(std::string rel, VecOwn<Expression> expressions, Own<Condition> condition = mk<True>())
            : Insert(NK_GuardedInsert, rel, std::move(expressions)), condition(std::move(condition)) {}

    GuardedInsert(std::string rel, VecOwn<Expression> expressions, Own<Condition> condition,
            std::string claimSet, std::vector<std::size_t> claimKeys)
            : Insert(NK_GuardedInsert, rel, std::move(expressions)), condition(std::move(condition)),
              claimSet(std::move(claimSet)), claimKeys(std::move(claimKeys)) {}

    /** @brief Get guarded condition */
    const Condition* getCondition() const {
        return condition.get();
    }

    /** @brief Claim form: name of the relation whose key set is claimed ("" for the condition form) */
    const std::string& getClaimSet() const {
        return claimSet;
    }

    /** @brief Claim form: head columns of the key, in order (empty for the condition form) */
    const std::vector<std::size_t>& getClaimKeys() const {
        return claimKeys;
    }

    bool isClaim() const {
        return !claimKeys.empty();
    }

    GuardedInsert* cloning() const override {
        VecOwn<Expression> newValues;
        for (auto& expr : expressions) {
            newValues.emplace_back(expr->cloning());
        }
        Own<Condition> newCondition(condition->cloning());
        return new GuardedInsert(relation, std::move(newValues), std::move(newCondition), claimSet, claimKeys);
    }

    void apply(const NodeMapper& map) override {
        for (auto& expr : expressions) {
            expr = map(std::move(expr));
        }
        condition = map(std::move(condition));
    }

    static bool classof(const Node* n) {
        return n->getKind() == NK_GuardedInsert;
    }

protected:
    void print(std::ostream& os, int tabpos) const override {
        os << times(" ", tabpos);
        os << "INSERT (" << join(expressions, ", ", print_deref<Own<Expression>>()) << ") INTO " << relation;
        if (isClaim()) {
            os << " IF CLAIM " << claimSet << "(" << join(claimKeys, ",") << ")";
        }
        if (!isTrue(condition.get())) {
            os << " IF " << *condition << std::endl;
        } else {
            os << std::endl;
        }
    }

    bool equal(const Node& node) const override {
        const auto& other = asAssert<GuardedInsert>(node);
        return relation == other.relation && equal_targets(expressions, other.expressions) &&
               equal_ptr(condition, other.condition) && claimSet == other.claimSet &&
               claimKeys == other.claimKeys;
    }

    NodeVec getChildren() const override {
        auto res = Insert::getChildren();
        res.push_back(condition.get());
        return res;
    }

    /* Guarded condition */
    Own<Condition> condition;

    /* Claim form: relation of the key set and key columns */
    std::string claimSet;
    std::vector<std::size_t> claimKeys;
};

}  // namespace souffle::ram
