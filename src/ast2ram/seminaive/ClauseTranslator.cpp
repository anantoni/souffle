/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2021, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file ClauseTranslator.h
 *
 * Translator for clauses from AST to RAM
 *
 ***********************************************************************/

#include "ast2ram/seminaive/ClauseTranslator.h"
#include "Global.h"
#include "LogStatement.h"
#include "ast/Aggregator.h"
#include "ast/BranchInit.h"
#include "ast/Clause.h"
#include "ast/Constant.h"
#include "ast/IntrinsicAggregator.h"
#include "ast/IntrinsicFunctor.h"
#include "ast/NilConstant.h"
#include "ast/NumericConstant.h"
#include "ast/RecordInit.h"
#include "ast/Relation.h"
#include "ast/StringConstant.h"
#include "ast/SubsumptiveClause.h"
#include "ast/UnnamedVariable.h"
#include "ast/Variable.h"
#include "ast/analysis/Functor.h"
#include "ast/utility/Utils.h"
#include "ast/utility/Visitor.h"
#include "ast2ram/utility/Location.h"
#include "ast2ram/utility/SipsMetric.h"
#include "ast2ram/utility/TranslatorContext.h"
#include "ast2ram/utility/Utils.h"
#include "ast2ram/utility/ValueIndex.h"
#include "ram/Aggregate.h"
#include "ram/LogSize.h"
#include "ram/PlanChoice.h"
#include "ram/Clear.h"
#include "ram/Break.h"
#include "ram/Conjunction.h"
#include "ram/Constraint.h"
#include "ram/RelationSize.h"
#include "ram/DebugInfo.h"
#include "ram/EmptinessCheck.h"
#include "ram/EstimateJoinSize.h"
#include "ram/ExistenceCheck.h"
#include "ram/Filter.h"
#include "ram/True.h"
#include "RelationTag.h"
#include "ast/FunctionalConstraint.h"
#include "ram/FloatConstant.h"
#include "ram/GuardedInsert.h"
#include "ram/Insert.h"
#include "ram/IntrinsicAggregator.h"
#include "ram/LogRelationTimer.h"
#include "ram/Negation.h"
#include "ram/NestedIntrinsicOperator.h"
#include "ram/Query.h"
#include "ram/Scan.h"
#include "ram/Sequence.h"
#include "ram/SignedConstant.h"
#include "ram/StringConstant.h"
#include "ram/TupleElement.h"
#include "ram/UnpackRecord.h"
#include "ram/UnsignedConstant.h"
#include "ram/UserDefinedAggregator.h"
#include "ram/utility/Utils.h"
#include "souffle/TypeAttribute.h"
#include "souffle/utility/StringUtil.h"
#include <cstdlib>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <unordered_set>
#include <vector>

namespace souffle::ast2ram::seminaive {

ClauseTranslator::ClauseTranslator(const TranslatorContext& context, TranslationMode mode)
        : ast2ram::ClauseTranslator(context, mode), valueIndex(mk<ValueIndex>()) {}

ClauseTranslator::~ClauseTranslator() = default;

bool ClauseTranslator::isRecursive() const {
    return !sccAtoms.empty();
}

std::string ClauseTranslator::getClauseString(const ast::Clause& clause) const {
    auto renamedClone = clone(clause);

    // Update the head atom
    renamedClone->getHead()->setQualifiedName(
            ast::QualifiedName::fromString(getClauseAtomName(clause, clause.getHead())));

    // Update the body atoms
    const auto& cloneAtoms = ast::getBodyLiterals<ast::Atom>(*renamedClone);
    const auto& originalAtoms = ast::getBodyLiterals<ast::Atom>(clause);
    assert(originalAtoms.size() == cloneAtoms.size() && "clone should have same atoms");
    for (std::size_t i = 0; i < cloneAtoms.size(); i++) {
        auto cloneAtom = cloneAtoms.at(i);
        const auto* originalAtom = originalAtoms.at(i);
        assert(originalAtom->getQualifiedName() == cloneAtom->getQualifiedName() &&
                "atom sequence in clone should match");
        cloneAtom->setQualifiedName(ast::QualifiedName::fromString(getClauseAtomName(clause, originalAtom)));
    }

    return toString(*renamedClone);
}

std::string ClauseTranslator::getClauseAtomName(const ast::Clause& clause, const ast::Atom* atom) const {
    return getAtomName(clause, atom, sccAtoms, version, isRecursive(), mode);
}

Own<ram::Statement> ClauseTranslator::translateRecursiveClause(
        const ast::Clause& clause, const ast::RelationSet& scc, std::size_t version) {
    // Update version config
    sccAtoms = filter(ast::getBodyLiterals<ast::Atom>(clause),
            [&](auto* atom) { return contains(scc, context.getProgram()->getRelation(*atom)); });
    this->version = version;

    // Translate the resultant clause as would be done normally (or as two adaptive plans)
    Own<ram::Statement> rule = tryAdaptiveJoin(clause);
    if (rule == nullptr) {
        rule = tryDeltaFirst(clause);
    }
    if (rule == nullptr) {
        rule = translateNonRecursiveClause(clause);
    }

    // Add logging
    if (context.getGlobal()->config().has("profile")) {
        const std::string& relationName = getConcreteRelationName(clause.getHead()->getQualifiedName());
        const auto& srcLocation = clause.getSrcLoc();
        const std::string clauseText = stringify(toString(clause));
        const std::string logTimerStatement =
                LogStatement::tRecursiveRule(relationName, version, srcLocation, clauseText);
        const std::string logSizeStatement =
                LogStatement::nRecursiveRule(relationName, version, srcLocation, clauseText);
        rule = mk<ram::LogRelationTimer>(
                std::move(rule), logTimerStatement, getClauseAtomName(clause, clause.getHead()));
    }

    // Add debug info
    std::ostringstream ds;
    clause.printForDebugInfo(ds);
    ds << "\nin file ";
    ds << clause.getSrcLoc();
    // A version compiled as several plans (delta-first, adaptive join) is a sequence of queries:
    // give each query its own DebugInfo, so the plans stay rule tasks that a concurrent rule group
    // can take (a DebugInfo around a sequence is not a rule task and closes the group).
    if (auto* seq = as<ram::Sequence>(rule)) {
        bool allQueries = !seq->getStatements().empty();
        for (const auto* stmt : seq->getStatements()) {
            allQueries = allQueries && isA<ram::Query>(stmt);
        }
        if (allQueries) {
            VecOwn<ram::Statement> plans;
            for (auto* stmt : seq->getStatements()) {
                plans.push_back(mk<ram::DebugInfo>(clone(stmt), ds.str()));
            }
            return mk<ram::Sequence>(mk<ram::Sequence>(std::move(plans)));
        }
    }
    rule = mk<ram::DebugInfo>(std::move(rule), ds.str());

    // Add to loop body
    return mk<ram::Sequence>(std::move(rule));
}

Own<ram::Statement> ClauseTranslator::translateNonRecursiveClause(const ast::Clause& clause) {
    // Create the appropriate query
    if (isFact(clause)) {
        return createRamFactQuery(clause);
    }
    return createRamRuleQuery(clause);
}

Own<ram::Statement> ClauseTranslator::createRamFactQuery(const ast::Clause& clause) const {
    assert(isFact(clause) && "clause should be fact");
    assert(!isRecursive() && "recursive clauses cannot have facts");

    // Create a fact statement
    return mk<ram::Query>(createInsertion(clause));
}

Own<ram::Statement> ClauseTranslator::createRamRuleQuery(const ast::Clause& clause) {
    assert(isRule(clause) && "clause should be rule");

    // Index all variables and generators in the clause
    indexClause(clause);

    // Set up the RAM statement bottom-up
    auto op = createInsertion(clause);
    op = addBodyLiteralConstraints(clause, std::move(op));
    op = addVariableBindingConstraints(std::move(op));
    op = addGeneratorLevels(std::move(op), clause);
    op = addVariableIntroductions(clause, std::move(op));
    op = addEntryPoint(clause, std::move(op));
    return mk<ram::Query>(std::move(op));
}

Own<ram::Operation> ClauseTranslator::addEntryPoint(const ast::Clause& clause, Own<ram::Operation> op) const {
    auto cond = createCondition(clause);
    if (extraEntryCondition != nullptr) {
        cond = cond != nullptr ? Own<ram::Condition>(mk<ram::Conjunction>(std::move(cond), clone(extraEntryCondition)))
                               : clone(extraEntryCondition);
    }
    return cond != nullptr ? mk<ram::Filter>(std::move(cond), std::move(op)) : std::move(op);
}

Own<ram::Operation> ClauseTranslator::addVariableBindingConstraints(Own<ram::Operation> op) const {
    for (const auto& [_, references] : valueIndex->getVariableReferences()) {
        // Equate the first appearance to all other appearances
        assert(!references.empty() && "variable should appear at least once");
        const auto& first = *references.begin();
        for (const auto& reference : references) {
            if (first != reference && !valueIndex->isGenerator(reference.identifier)) {
                // TODO: float type equivalence check
                op = addEqualityCheck(
                        std::move(op), makeRamTupleElement(first), makeRamTupleElement(reference), false);
            }
        }
    }
    return op;
}

Own<ram::Operation> ClauseTranslator::createInsertion(const ast::Clause& clause) const {
    const auto head = clause.getHead();
    auto headRelationName = getClauseAtomName(clause, head);

    VecOwn<ram::Expression> values;
    for (const auto* arg : head->getArguments()) {
        values.push_back(context.translateValue(*valueIndex, arg));
    }

    // Propositions
    if (head->getArity() == 0) {
        return mk<ram::Filter>(mk<ram::EmptinessCheck>(headRelationName),
                mk<ram::Insert>(headRelationName, std::move(values)));
    }

    // Relations with functional dependency constraints: claim form if possible (parallel)
    if (auto claimKeys = getClaimKeys(clause)) {
        const auto* relation = context.getProgram()->getRelation(clause);
        return mk<ram::GuardedInsert>(headRelationName, std::move(values), mk<ram::True>(),
                getConcreteRelationName(relation->getQualifiedName()), std::move(*claimKeys));
    }
    if (auto guardedConditions = getFunctionalDependencies(clause)) {
        return mk<ram::GuardedInsert>(headRelationName, std::move(values), std::move(guardedConditions));
    }

    // Everything else
    return mk<ram::Insert>(headRelationName, std::move(values));
}

Own<ram::Operation> ClauseTranslator::addAtomScan(Own<ram::Operation> op, const ast::Atom* atom,
        const ast::Clause& clause, std::size_t curLevel) const {
    const ast::Atom* head = clause.getHead();

    // add constraints
    op = addConstantConstraints(curLevel, atom->getArguments(), std::move(op));

    // add check for emptiness for an atom
    op = mk<ram::Filter>(
            mk<ram::Negation>(mk<ram::EmptinessCheck>(getClauseAtomName(clause, atom))), std::move(op));

    // check whether all arguments are unnamed variables
    bool isAllArgsUnnamed = all_of(
            atom->getArguments(), [&](const ast::Argument* arg) { return isA<ast::UnnamedVariable>(arg); });

    // add a scan level
    if (atom->getArity() != 0 && !isAllArgsUnnamed) {
        if (head->getArity() == 0) {
            op = mk<ram::Break>(mk<ram::Negation>(mk<ram::EmptinessCheck>(getClauseAtomName(clause, head))),
                    std::move(op));
        }

        std::stringstream ss;
        if (context.getGlobal()->config().has("profile")) {
            ss << "@frequency-atom" << ';';
            ss << clause.getHead()->getQualifiedName() << ';';
            ss << version << ';';
            ss << stringify(getClauseString(clause)) << ';';
            ss << stringify(getClauseAtomName(clause, atom)) << ';';
            ss << stringify(toString(clause)) << ';';
            ss << curLevel << ';';
        }
        op = mk<ram::Scan>(getClauseAtomName(clause, atom), curLevel, std::move(op), ss.str());
    }

    return op;
}

Own<ram::Operation> ClauseTranslator::addRecordUnpack(
        Own<ram::Operation> op, const ast::RecordInit* rec, std::size_t curLevel) const {
    // add constant constraints
    op = addConstantConstraints(curLevel, rec->getArguments(), std::move(op));

    // add an unpack level
    const Location& loc = valueIndex->getDefinitionPoint(*rec);
    op = mk<ram::UnpackRecord>(std::move(op), curLevel, makeRamTupleElement(loc), rec->getArguments().size());
    return op;
}

Own<ram::Operation> ClauseTranslator::addAdtUnpack(
        Own<ram::Operation> op, const ast::BranchInit* adt, std::size_t curLevel) const {
    assert(!context.isADTEnum(adt) && "ADT enums should not be unpacked");

    std::vector<ast::Argument*> branchArguments;

    std::size_t branchLevel;
    // only for ADT with arity less than two (= simple)
    // add padding for branch id
    auto dummyArg = mk<ast::UnnamedVariable>();

    if (context.isADTBranchSimple(adt)) {
        // for ADT with arity < 2, we have a single level
        branchLevel = curLevel;
        branchArguments.push_back(dummyArg.get());
    } else {
        // for ADT with arity < 2, we have two levels of
        // nesting, the second one being for the arguments
        branchLevel = curLevel - 1;
    }

    for (auto* arg : adt->getArguments()) {
        branchArguments.push_back(arg);
    }

    // set branch tag constraint
    op = addEqualityCheck(std::move(op), mk<ram::TupleElement>(branchLevel, 0),
            mk<ram::SignedConstant>(context.getADTBranchId(adt)), false);

    if (context.isADTBranchSimple(adt)) {
        op = addConstantConstraints(branchLevel, branchArguments, std::move(op));
    } else {
        op = addConstantConstraints(curLevel, branchArguments, std::move(op));
        op = mk<ram::UnpackRecord>(
                std::move(op), curLevel, mk<ram::TupleElement>(branchLevel, 1), branchArguments.size());
    }

    const Location& loc = valueIndex->getDefinitionPoint(*adt);
    // add an unpack level for main record
    op = mk<ram::UnpackRecord>(std::move(op), branchLevel, makeRamTupleElement(loc), 2);

    return op;
}

Own<ram::Operation> ClauseTranslator::addVariableIntroductions(
        const ast::Clause& clause, Own<ram::Operation> op) {
    for (std::size_t p = operators.size(); p > 0; p--) {
        std::size_t i = p - 1;
        const auto* curOp = operators.at(i);
        if (const auto* atom = as<ast::Atom>(curOp)) {
            // add atom arguments through a scan
            op = addAtomScan(std::move(op), atom, clause, i);
        } else if (const auto* rec = as<ast::RecordInit>(curOp)) {
            // add record arguments through an unpack
            op = addRecordUnpack(std::move(op), rec, i);
        } else if (const auto* adt = as<ast::BranchInit>(curOp)) {
            // add adt arguments through an unpack
            op = addAdtUnpack(std::move(op), adt, i);
            if (!context.isADTBranchSimple(adt)) {
                // for non-simple ADTs (arity > 1), we introduced two
                // nesting levels
                p--;
            }
        } else {
            fatal("Unsupported AST node for creation of scan-level!");
        }
    }
    return op;
}

Own<ram::Operation> ClauseTranslator::instantiateAggregator(Own<ram::Operation> op, const ast::Clause& clause,
        const ast::Aggregator* agg, std::size_t curLevel) const {
    auto addAggEqCondition = [&](Own<ram::Condition> aggr, Own<ram::Expression> value, std::size_t pos) {
        if (isUndefValue(value.get())) return aggr;

        // TODO: float type equivalence check
        return addConjunctiveTerm(
                std::move(aggr), mk<ram::Constraint>(BinaryConstraintOp::EQ,
                                         mk<ram::TupleElement>(curLevel, pos), std::move(value)));
    };

    Own<ram::Condition> aggCond;

    // translate constraints of sub-clause
    for (const auto* lit : agg->getBodyLiterals()) {
        // literal becomes a constraint
        if (auto condition = context.translateConstraint(*valueIndex, lit)) {
            aggCond = addConjunctiveTerm(std::move(aggCond), std::move(condition));
        }
    }

    // translate arguments of atom to conditions
    const auto& aggBodyAtoms =
            filter(agg->getBodyLiterals(), [&](const ast::Literal* lit) { return isA<ast::Atom>(lit); });
    assert(aggBodyAtoms.size() == 1 && "exactly one atom should exist per aggregator body");
    const auto* aggAtom = static_cast<const ast::Atom*>(aggBodyAtoms.at(0));

    const auto& aggAtomArgs = aggAtom->getArguments();
    for (std::size_t i = 0; i < aggAtomArgs.size(); i++) {
        const auto* arg = aggAtomArgs.at(i);

        // variable bindings are issued differently since we don't want self
        // referential variable bindings
        if (auto* var = as<ast::Variable>(arg)) {
            for (auto&& loc : valueIndex->getVariableReferences(var->getName())) {
                if (curLevel != loc.identifier || i != loc.element) {
                    aggCond = addAggEqCondition(std::move(aggCond), makeRamTupleElement(loc), i);
                    break;
                }
            }
        } else {
            assert(arg != nullptr && "aggregator argument cannot be nullptr");
            auto value = context.translateValue(*valueIndex, arg);
            aggCond = addAggEqCondition(std::move(aggCond), std::move(value), i);
        }
    }

    // translate aggregate expression
    const auto* aggExpr = agg->getTargetExpression();
    auto expr = aggExpr ? context.translateValue(*valueIndex, aggExpr) : nullptr;

    auto aggregator = [&]() -> Own<ram::Aggregator> {
        if (const auto* ia = as<ast::IntrinsicAggregator>(agg)) {
            return mk<ram::IntrinsicAggregator>(context.getOverloadedAggregatorOperator(*ia));
        } else if (const auto* uda = as<ast::UserDefinedAggregator>(agg)) {
            return mk<ram::UserDefinedAggregator>(uda->getBaseOperatorName(),
                    context.translateValue(*valueIndex, uda->getInit()),
                    context.getFunctorParamTypeAtributes(*uda), context.getFunctorReturnTypeAttribute(*uda),
                    context.isStatefulFunctor(*uda));
        } else {
            fatal("Unhandled aggregate operation");
        }
    }();

    // add Ram-Aggregation layer
    return mk<ram::Aggregate>(std::move(op), std::move(aggregator), getClauseAtomName(clause, aggAtom),
            expr ? std::move(expr) : mk<ram::UndefValue>(), aggCond ? std::move(aggCond) : mk<ram::True>(),
            curLevel);
}

Own<ram::Operation> ClauseTranslator::instantiateMultiResultFunctor(
        Own<ram::Operation> op, const ast::IntrinsicFunctor& inf, std::size_t curLevel) const {
    VecOwn<ram::Expression> args;
    for (auto&& x : inf.getArguments()) {
        args.push_back(context.translateValue(*valueIndex, x));
    }

    auto func_op = [&]() -> ram::NestedIntrinsicOp {
        switch (context.getOverloadedFunctorOp(inf)) {
            case FunctorOp::RANGE: return ram::NestedIntrinsicOp::RANGE;
            case FunctorOp::URANGE: return ram::NestedIntrinsicOp::URANGE;
            case FunctorOp::FRANGE: return ram::NestedIntrinsicOp::FRANGE;

            default: fatal("missing case handler or bad code-gen");
        }
    };

    return mk<ram::NestedIntrinsicOperator>(func_op(), std::move(args), std::move(op), curLevel);
}

Own<ram::Operation> ClauseTranslator::addGeneratorLevels(
        Own<ram::Operation> op, const ast::Clause& clause) const {
    std::size_t curLevel = operators.size() + generators.size() - 1;
    for (const auto* generator : reverse(generators)) {
        if (auto agg = as<ast::Aggregator>(generator)) {
            op = instantiateAggregator(std::move(op), clause, agg, curLevel);
        } else if (const auto* inf = as<ast::IntrinsicFunctor>(generator)) {
            op = instantiateMultiResultFunctor(std::move(op), *inf, curLevel);
        } else {
            assert(false && "unhandled generator");
        }
        curLevel--;
    }
    return op;
}

Own<ram::Operation> ClauseTranslator::addDistinct(
        Own<ram::Operation> op, const ast::Atom* atom1, const ast::Atom* atom2) const {
    std::size_t arity = atom1->getArity();

    VecOwn<ram::Condition> conditions;
    auto args1 = atom1->getArguments();
    auto args2 = atom2->getArguments();
    for (std::size_t i = 0; i < arity; i++) {
        Own<ram::Expression> a1 = context.translateValue(*valueIndex, args1[i]);
        Own<ram::Expression> a2 = context.translateValue(*valueIndex, args2[i]);
        if (*a1 != *a2) {
            conditions.push_back(mk<ram::Constraint>(BinaryConstraintOp::EQ, std::move(a1), std::move(a2)));
        }
    }
    return mk<ram::Filter>(mk<ram::Negation>(toCondition(conditions)), std::move(op));
}

Own<ram::Operation> ClauseTranslator::addNegatedDeltaAtom(
        Own<ram::Operation> op, const ast::Atom* atom) const {
    std::size_t arity = atom->getArity();
    std::string name = getDeltaRelationName(atom->getQualifiedName());

    if (arity == 0) {
        // for a nullary, negation is a simple emptiness check
        return mk<ram::Filter>(mk<ram::EmptinessCheck>(name), std::move(op));
    }

    // else, we construct the atom and create a negation
    VecOwn<ram::Expression> values;
    auto args = atom->getArguments();
    for (std::size_t i = 0; i < arity; i++) {
        values.push_back(context.translateValue(*valueIndex, args[i]));
    }

    return mk<ram::Filter>(
            mk<ram::Negation>(mk<ram::ExistenceCheck>(name, std::move(values))), std::move(op));
}

Own<ram::Operation> ClauseTranslator::addNegatedAtom(
        Own<ram::Operation> op, const ast::Clause& /* clause */, const ast::Atom* atom) const {
    std::size_t arity = atom->getArity();
    std::string name = getConcreteRelationName(atom->getQualifiedName());

    if (arity == 0) {
        // for a nullary, negation is a simple emptiness check
        return mk<ram::Filter>(mk<ram::EmptinessCheck>(name), std::move(op));
    }

    // else, we construct the atom and create a negation
    VecOwn<ram::Expression> values;
    auto args = atom->getArguments();
    for (std::size_t i = 0; i < arity; i++) {
        values.push_back(context.translateValue(*valueIndex, args[i]));
    }
    return mk<ram::Filter>(
            mk<ram::Negation>(mk<ram::ExistenceCheck>(name, std::move(values))), std::move(op));
}

Own<ram::Operation> ClauseTranslator::addBodyLiteralConstraints(
        const ast::Clause& clause, Own<ram::Operation> op) const {
    for (const auto* lit : clause.getBodyLiterals()) {
        // constraints become literals
        if (auto condition = context.translateConstraint(*valueIndex, lit)) {
            op = mk<ram::Filter>(std::move(condition), std::move(op));
        }
    }

    if (isA<ast::SubsumptiveClause>(clause)) {
        if (mode == SubsumeRejectNewNew || mode == SubsumeDeleteCurrentCurrent) {
            // find the dominated / dominating heads
            const auto& body = clause.getBodyLiterals();
            auto dominatedHeadAtom = dynamic_cast<const ast::Atom*>(body[0]);
            auto dominatingHeadAtom = dynamic_cast<const ast::Atom*>(body[1]);
            op = addDistinct(std::move(op), dominatedHeadAtom, dominatingHeadAtom);
        }
        return op;
    }

    if (isRecursive()) {
        if (clause.getHead()->getArity() > 0) {
            // also negate the head
            op = addNegatedAtom(std::move(op), clause, clause.getHead());
        }

        // also add in prev stuff
        for (std::size_t i = version + 1; i < sccAtoms.size(); i++) {
            op = addNegatedDeltaAtom(std::move(op), sccAtoms.at(i));
        }
    }

    return op;
}

Own<ram::Condition> ClauseTranslator::createCondition(const ast::Clause& clause) const {
    const auto head = clause.getHead();

    // add stopping criteria for nullary relations
    // (if it contains already the null tuple, don't re-compute)
    if (isRecursive() && head->getArity() == 0) {
        return mk<ram::EmptinessCheck>(getConcreteRelationName(head->getQualifiedName()));
    }
    return nullptr;
}

Own<ram::Expression> ClauseTranslator::translateConstant(const ast::Constant& constant) const {
    if (auto strConstant = as<ast::StringConstant>(constant)) {
        return mk<ram::StringConstant>(strConstant->getConstant());
    } else if (isA<ast::NilConstant>(&constant)) {
        return mk<ram::SignedConstant>(0);
    } else if (auto* numConstant = as<ast::NumericConstant>(constant)) {
        switch (context.getInferredNumericConstantType(*numConstant)) {
            case ast::NumericConstant::Type::Int:
                return mk<ram::SignedConstant>(RamSignedFromString(numConstant->getConstant(), nullptr, 0));
            case ast::NumericConstant::Type::Uint:
                return mk<ram::UnsignedConstant>(
                        RamUnsignedFromString(numConstant->getConstant(), nullptr, 0));
            case ast::NumericConstant::Type::Float:
                return mk<ram::FloatConstant>(RamFloatFromString(numConstant->getConstant()));
        }
    }
    fatal("unaccounted-for constant");
}

Own<ram::Operation> ClauseTranslator::addEqualityCheck(
        Own<ram::Operation> op, Own<ram::Expression> lhs, Own<ram::Expression> rhs, bool isFloat) const {
    auto eqOp = isFloat ? BinaryConstraintOp::FEQ : BinaryConstraintOp::EQ;
    auto eqConstraint = mk<ram::Constraint>(eqOp, std::move(lhs), std::move(rhs));
    return mk<ram::Filter>(std::move(eqConstraint), std::move(op));
}

Own<ram::Operation> ClauseTranslator::addConstantConstraints(
        std::size_t curLevel, const std::vector<ast::Argument*>& arguments, Own<ram::Operation> op) const {
    for (std::size_t i = 0; i < arguments.size(); i++) {
        const auto* argument = arguments.at(i);
        if (const auto* numericConstant = as<ast::NumericConstant>(argument)) {
            bool isFloat = context.getInferredNumericConstantType(*numericConstant) ==
                           ast::NumericConstant::Type::Float;
            auto lhs = mk<ram::TupleElement>(curLevel, i);
            auto rhs = translateConstant(*numericConstant);
            op = addEqualityCheck(std::move(op), std::move(lhs), std::move(rhs), isFloat);
        } else if (const auto* constant = as<ast::Constant>(argument)) {
            auto lhs = mk<ram::TupleElement>(curLevel, i);
            auto rhs = translateConstant(*constant);
            op = addEqualityCheck(std::move(op), std::move(lhs), std::move(rhs), false);
        } else if (const auto* adt = as<ast::BranchInit>(argument)) {
            if (context.isADTEnum(adt)) {
                auto lhs = mk<ram::TupleElement>(curLevel, i);
                auto rhs = mk<ram::SignedConstant>(context.getADTBranchId(adt));
                op = addEqualityCheck(std::move(op), std::move(lhs), std::move(rhs), false);
            }
        }
    }

    return op;
}

std::optional<std::vector<std::size_t>> ClauseTranslator::getClaimKeys(const ast::Clause& clause) const {
    const auto* relation = context.getProgram()->getRelation(clause);
    if (relation->getFunctionalDependencies().empty()) {
        return std::nullopt;
    }
    // SOUFFLE_CHOICE_CLAIM=0 at compile time keeps the condition form (serial queries)
    if (const char* env = std::getenv("SOUFFLE_CHOICE_CLAIM"); env != nullptr && std::string(env) == "0") {
        return std::nullopt;
    }
    // The key set must see every tuple of the relation: no loaded tuples, no size limit, no
    // subsumption (which deletes tuples), plain B-tree representations only.
    const auto& name = relation->getQualifiedName();
    auto repr = relation->getRepresentation();
    if (!context.getLoadDirectives(name).empty() || context.hasSizeLimit(relation) ||
            context.hasSubsumptiveClause(name) ||
            (repr != RelationRepresentation::DEFAULT && repr != RelationRepresentation::BTREE)) {
        return std::nullopt;
    }
    // exactly one distinct key (with several keys, claiming them one by one is not atomic)
    const ast::FunctionalConstraint* key = nullptr;
    for (const auto* fd : relation->getFunctionalDependencies()) {
        if (key == nullptr) {
            key = fd;
        } else if (!key->equivalentConstraint(*fd)) {
            return std::nullopt;
        }
    }
    std::set<std::string> keyNames;
    for (const auto* k : key->getKeys()) {
        keyNames.insert(k->getName());
    }
    std::vector<std::size_t> cols;
    const auto& attributes = relation->getAttributes();
    for (std::size_t i = 0; i < attributes.size(); ++i) {
        if (contains(keyNames, attributes[i]->getName())) {
            cols.push_back(i);
        }
    }
    if (cols.empty()) {
        return std::nullopt;
    }
    return cols;
}

Own<ram::Condition> ClauseTranslator::getFunctionalDependencies(const ast::Clause& clause) const {
    const auto* head = clause.getHead();
    const auto* relation = context.getProgram()->getRelation(clause);
    if (relation->getFunctionalDependencies().empty()) {
        return nullptr;
    }

    std::string headRelationName = getClauseAtomName(clause, head);
    const auto& attributes = relation->getAttributes();
    const auto& headArgs = head->getArguments();

    // Impose the functional dependencies of the relation on each INSERT
    VecOwn<ram::Condition> dependencies;
    std::vector<const ast::FunctionalConstraint*> addedConstraints;
    for (const auto* fd : relation->getFunctionalDependencies()) {
        // Skip if already seen
        bool alreadySeen = false;
        for (const auto* other : addedConstraints) {
            if (other->equivalentConstraint(*fd)) {
                alreadySeen = true;
                break;
            }
        }
        if (alreadySeen) {
            continue;
        }

        // Remove redundant attributes within the same key
        addedConstraints.push_back(fd);
        std::set<std::string> keys;
        for (auto key : fd->getKeys()) {
            keys.insert(key->getName());
        }

        // Grab the necessary head arguments
        VecOwn<ram::Expression> vals;
        VecOwn<ram::Expression> valsCopy;
        for (std::size_t i = 0; i < attributes.size(); ++i) {
            const auto attribute = attributes[i];
            if (contains(keys, attribute->getName())) {
                // If this particular source argument matches the head argument, insert it.
                vals.push_back(context.translateValue(*valueIndex, headArgs.at(i)));
                valsCopy.push_back(context.translateValue(*valueIndex, headArgs.at(i)));
            } else {
                // Otherwise insert ⊥
                vals.push_back(mk<ram::UndefValue>());
                valsCopy.push_back(mk<ram::UndefValue>());
            }
        }

        if (isRecursive()) {
            // If we are in a recursive clause, need to guard both new and original relation.
            dependencies.push_back(
                    mk<ram::Negation>(mk<ram::ExistenceCheck>(headRelationName, std::move(vals))));
            dependencies.push_back(mk<ram::Negation>(mk<ram::ExistenceCheck>(
                    getConcreteRelationName(relation->getQualifiedName()), std::move(valsCopy))));
        } else {
            dependencies.push_back(
                    mk<ram::Negation>(mk<ram::ExistenceCheck>(headRelationName, std::move(vals))));
        }
    }

    return ram::toCondition(dependencies);
}

std::vector<ast::Atom*> ClauseTranslator::getAtomOrdering(const ast::Clause& clause) const {
    auto atoms = ast::getBodyLiterals<ast::Atom>(clause);
    return reorderAtoms(atoms, getAtomOrderIndices(clause));
}

std::vector<std::size_t> ClauseTranslator::getAtomOrderIndices(const ast::Clause& clause) const {
    if (orderOverride.has_value()) {
        return *orderOverride;
    }
    auto atoms = ast::getBodyLiterals<ast::Atom>(clause);

    // stick to the plan if we have one set
    auto* plan = clause.getExecutionPlan();
    if (plan != nullptr) {
        auto orders = plan->getOrders();
        if (contains(orders, version)) {
            // get the imposed order, and change it to start at zero
            const auto& order = orders.at(version);
            std::vector<std::size_t> newOrder(order->getOrder().size());
            std::transform(order->getOrder().begin(), order->getOrder().end(), newOrder.begin(),
                    [](std::size_t i) -> std::size_t { return i - 1; });
            return newOrder;
        }
    }

    std::vector<std::string> atomNames;
    for (auto* atom : atoms) {
        atomNames.push_back(getClauseAtomName(clause, atom));
    }
    return context.getSipsMetric()->getReordering(&clause, atomNames);
}

/**
 * Adaptive join order. For a semi-naive rule version with one delta atom D, build a second
 * plan that swaps the outermost loop: if the default plan starts with D, the alternative starts
 * with the atom X that the default plan joins next; otherwise the alternative starts with D and
 * X is the default outermost atom. At run time the version executes exactly one of the two
 * plans, chosen by comparing |D| with |X| (the smaller relation becomes the outer loop).
 * Both plans compute the same join, so the result is unchanged.
 */
Own<ram::Statement> ClauseTranslator::tryAdaptiveJoin(const ast::Clause& clause) {
    if (!context.getGlobal()->config().has("adaptive-join") || mode != DEFAULT) {
        return nullptr;
    }
    const auto* sips = dynamic_cast<const ast::StaticSipsMetric*>(context.getSipsMetric());
    if (sips == nullptr) {
        return nullptr;
    }
    auto atoms = ast::getBodyLiterals<ast::Atom>(clause);
    // Only binary joins (delta x one other positive atom): there the cost of either loop order is
    // |outer| index probes into the inner relation with the same output, so the smaller relation
    // should be the outer loop. With more atoms the rest of the plan (fan-out of later atoms)
    // dominates and plain sizes are a bad cost model (measured: MethodHandle rules 30x slower).
    if (atoms.size() != 2) {
        return nullptr;
    }
    std::vector<std::string> atomNames;
    std::size_t delta = atoms.size();
    std::size_t numDelta = 0;
    for (std::size_t i = 0; i < atoms.size(); i++) {
        atomNames.push_back(getClauseAtomName(clause, atoms[i]));
        if (isPrefix("@delta_", atomNames.back())) {
            delta = i;
            numDelta++;
        }
        if (atoms[i]->getArity() == 0) {
            return nullptr;
        }
    }
    if (numDelta != 1) {
        return nullptr;
    }
    auto orderA = getAtomOrderIndices(clause);
    std::size_t other;
    std::vector<std::size_t> orderB;
    bool bWhenDeltaBigger;
    if (orderA[0] == delta) {
        other = orderA[1];
        orderB = sips->getReorderingWithFirst(&clause, atomNames, other);
        bWhenDeltaBigger = true;
    } else {
        other = orderA[0];
        orderB = sips->getReorderingWithFirst(&clause, atomNames, delta);
        bWhenDeltaBigger = false;
    }
    if (orderB == orderA) {
        return nullptr;
    }
    // The other atom must be outside the recursive stratum: then the extra plan only adds an
    // index on a relation that never changes inside the loop, and no extra index on a relation
    // that receives inserts every iteration (which also changes index choice for other rules).
    if (contains(sccAtoms, atoms[other])) {
        return nullptr;
    }
    // |other| < |delta|
    Own<ram::Condition> deltaBigger = mk<ram::Constraint>(BinaryConstraintOp::LT,
            mk<ram::RelationSize>(atomNames[other]), mk<ram::RelationSize>(atomNames[delta]));
    Own<ram::Condition> condB =
            bWhenDeltaBigger ? std::move(deltaBigger) : Own<ram::Condition>(mk<ram::Negation>(std::move(deltaBigger)));
    Own<ram::Condition> condA = mk<ram::Negation>(clone(condB));

    ClauseTranslator alt(context, mode);
    alt.sccAtoms = sccAtoms;
    alt.version = version;
    alt.orderOverride = orderB;
    alt.extraEntryCondition = std::move(condB);
    extraEntryCondition = std::move(condA);

    auto queryA = translateNonRecursiveClause(clause);
    auto queryB = alt.translateNonRecursiveClause(clause);
    return mk<ram::Sequence>(std::move(queryA), std::move(queryB));
}

/**
 * Delta-first variant. A semi-naive rule version whose delta atom D is not the outermost loop
 * scans the outermost relation in full every iteration, even when D holds a handful of tuples.
 * For such a version a second plan is compiled that starts with D; the rest of that plan is
 * ordered by the max-bound SIPS (most bound arguments first, ties by body position). At run
 * time the version executes exactly one of the two plans:
 *
 *   QUERY IF |D| >  N  (the version as before: its SIPS or .plan join order)
 *   QUERY IF |D| <= N  (the delta-first plan)
 *
 * N = --delta-first, an absolute tuple count (0 turns the variant off). Both plans compute the
 * same join, so the result is unchanged. The test |D| <= N stops counting after N+1 tuples in
 * compiled programs. The delta-first plan adds the searches it needs; index selection adds or
 * extends indexes for them (souffle --show=... or the generated code shows which).
 */
Own<ram::Statement> ClauseTranslator::tryDeltaFirst(const ast::Clause& clause) {
    const auto& config = context.getGlobal()->config();
    if (mode != DEFAULT || !isRecursive() || config.has("provenance") || !config.has("delta-first")) {
        return nullptr;
    }
    const std::string& limitText = config.get("delta-first");
    if (limitText.empty() || !isNumber(limitText.c_str())) {
        return nullptr;
    }
    const RamUnsigned limit = RamUnsignedFromString(limitText, nullptr, 0);
    if (limit == 0) {
        return nullptr;
    }
    const auto* sips = dynamic_cast<const ast::StaticSipsMetric*>(context.getDeltaFirstSipsMetric());
    if (sips == nullptr) {
        return nullptr;
    }

    auto atoms = ast::getBodyLiterals<ast::Atom>(clause);
    if (atoms.size() < 2 || version >= sccAtoms.size()) {
        return nullptr;
    }
    const ast::Atom* deltaAtom = sccAtoms.at(version);
    if (deltaAtom->getArity() == 0) {
        return nullptr;
    }
    std::vector<std::string> atomNames;
    std::size_t delta = atoms.size();
    for (std::size_t i = 0; i < atoms.size(); i++) {
        atomNames.push_back(getClauseAtomName(clause, atoms[i]));
        if (atoms[i] == deltaAtom) {
            delta = i;
        }
    }
    if (delta == atoms.size() || !isPrefix("@delta_", atomNames[delta])) {
        return nullptr;
    }
    // A version with a user .plan runs exactly the user's order (as stock Souffle), with no
    // delta-first variant and no chooser site; --autoplan-userplans gives such versions the
    // variant too (and with --autoplan, the chooser may then override the user's order).
    if (!config.has("autoplan-userplans") && !orderOverride.has_value()) {
        const auto* plan = clause.getExecutionPlan();
        if (plan != nullptr && contains(plan->getOrders(), version)) {
            return nullptr;
        }
    }
    auto orderA = getAtomOrderIndices(clause);
    if (orderA.empty() || orderA[0] == delta) {
        return nullptr;
    }
    auto orderB = sips->getReorderingWithFirst(&clause, atomNames, delta);
    if (orderB == orderA || orderB.empty() || orderB[0] != delta) {
        return nullptr;
    }
    // No cross product: every later atom must share a top-level variable with the atoms before
    // it (a constant alone does not count). Otherwise each delta tuple would rescan that part of
    // the relation, up to N times the work of the plan this variant replaces.
    std::set<std::string> boundVars;
    for (std::size_t pos = 0; pos < orderB.size(); pos++) {
        const ast::Atom* atom = atoms[orderB[pos]];
        bool joined = pos == 0 || atom->getArity() == 0;
        for (const auto* arg : atom->getArguments()) {
            if (const auto* var = as<ast::Variable>(arg)) {
                joined = joined || contains(boundVars, var->getName());
            }
        }
        if (!joined) {
            return nullptr;
        }
        for (const auto* arg : atom->getArguments()) {
            if (const auto* var = as<ast::Variable>(arg)) {
                boundVars.insert(var->getName());
            }
        }
    }

    const std::string& deltaName = atomNames[delta];
    // --autoplan (compiled programs): the plan is chosen per round from measured costs, starting
    // from the size rule below (docs/autoplan.md); the interpreter keeps the size rule
    const bool compiled = config.has("generate") || config.has("compile") || config.has("dl-program") ||
                          config.has("generate-many") || config.has("compile-many");
    std::optional<std::size_t> site;
    std::string siteLabel;
    if (config.has("autoplan") && compiled) {
        site = context.newPlanSite();
        std::stringstream lbl;
        lbl << getConcreteRelationName(clause.getHead()->getQualifiedName()) << " v" << version << " "
            << deltaName << " " << clause.getSrcLoc();
        siteLabel = lbl.str();
        for (auto& ch : siteLabel) {
            if (ch == '\n' || ch == '\t') ch = ' ';
        }
    }
    auto deltaIsSmall = [&]() -> Own<ram::Condition> {
        if (site) {
            return mk<ram::PlanChoice>(deltaName, atomNames[orderA[0]], limit, *site, siteLabel);
        }
        return mk<ram::Constraint>(BinaryConstraintOp::ULE, mk<ram::RelationSize>(deltaName),
                mk<ram::UnsignedConstant>(limit));
    };

    ClauseTranslator alt(context, mode);
    alt.sccAtoms = sccAtoms;
    alt.version = version;
    alt.orderOverride = orderB;
    alt.extraEntryCondition = deltaIsSmall();
    extraEntryCondition = mk<ram::Negation>(deltaIsSmall());

    VecOwn<ram::Statement> seq;
    seq.push_back(translateNonRecursiveClause(clause));
    seq.push_back(alt.translateNonRecursiveClause(clause));
    extraEntryCondition = nullptr;

    // profile: per iteration, 1 if the delta-first plan ran with a non-empty delta
    if (config.has("profile")) {
        const std::string fired = context.newDeltaFirstRelation();
        seq.push_back(mk<ram::Clear>(fired));
        seq.push_back(mk<ram::Query>(mk<ram::Filter>(
                mk<ram::Conjunction>(mk<ram::Negation>(mk<ram::EmptinessCheck>(deltaName)), deltaIsSmall()),
                mk<ram::Insert>(fired, VecOwn<ram::Expression>{}))));
        std::stringstream msg;
        msg << "@delta-first;" << getConcreteRelationName(clause.getHead()->getQualifiedName()) << ";"
            << version << ";" << deltaName << ";";
        seq.push_back(mk<ram::LogSize>(fired, msg.str()));
    }
    return mk<ram::Sequence>(std::move(seq));
}

std::size_t ClauseTranslator::addOperatorLevel(const ast::Node* node) {
    std::size_t nodeLevel = operators.size() + generators.size();
    operators.push_back(node);
    return nodeLevel;
}

std::size_t ClauseTranslator::addGeneratorLevel(const ast::Argument* arg) {
    std::size_t generatorLevel = operators.size() + generators.size();
    generators.push_back(arg);
    return generatorLevel;
}

void ClauseTranslator::indexNodeArguments(
        std::size_t nodeLevel, const std::vector<ast::Argument*>& nodeArgs) {
    for (std::size_t i = 0; i < nodeArgs.size(); i++) {
        const auto& arg = nodeArgs.at(i);

        // check for variable references
        if (const auto* var = as<ast::Variable>(arg)) {
            valueIndex->addVarReference(var->getName(), nodeLevel, i);
        }

        // check for nested records
        if (const auto* rec = as<ast::RecordInit>(arg)) {
            valueIndex->setRecordDefinition(*rec, nodeLevel, i);

            // introduce new nesting level for unpack
            auto unpackLevel = addOperatorLevel(rec);
            indexNodeArguments(unpackLevel, rec->getArguments());
        }

        // check for nested ADT branches
        if (const auto* adt = as<ast::BranchInit>(arg)) {
            if (!context.isADTEnum(adt)) {
                valueIndex->setAdtDefinition(*adt, nodeLevel, i);
                auto unpackLevel = addOperatorLevel(adt);

                if (context.isADTBranchSimple(adt)) {
                    std::vector<ast::Argument*> arguments;
                    auto dummyArg = mk<ast::UnnamedVariable>();
                    arguments.push_back(dummyArg.get());
                    for (auto* arg : adt->getArguments()) {
                        arguments.push_back(arg);
                    }
                    indexNodeArguments(unpackLevel, arguments);
                } else {
                    auto argumentUnpackLevel = addOperatorLevel(adt);
                    indexNodeArguments(argumentUnpackLevel, adt->getArguments());
                }
            }
        }
    }
}

void ClauseTranslator::indexGenerator(const ast::Argument& arg) {
    std::size_t aggLoc = addGeneratorLevel(&arg);
    valueIndex->setGeneratorLoc(arg, Location({aggLoc, 0}));
}

void ClauseTranslator::indexAtoms(const ast::Clause& clause) {
    for (const auto* atom : getAtomOrdering(clause)) {
        // give the atom the current level
        std::size_t scanLevel = addOperatorLevel(atom);
        indexNodeArguments(scanLevel, atom->getArguments());
    }
}

void ClauseTranslator::indexAggregatorBody(const ast::Aggregator& agg) {
    auto aggLoc = valueIndex->getGeneratorLoc(agg);

    // Get the single body atom inside the aggregator
    const auto& aggBodyAtoms =
            filter(agg.getBodyLiterals(), [&](const ast::Literal* lit) { return isA<ast::Atom>(lit); });
    assert(aggBodyAtoms.size() == 1 && "exactly one atom should exist per aggregator body");
    const auto* aggAtom = static_cast<const ast::Atom*>(aggBodyAtoms.at(0));

    // Add the variable references inside this atom
    const auto& aggAtomArgs = aggAtom->getArguments();
    for (std::size_t i = 0; i < aggAtomArgs.size(); i++) {
        const auto* arg = aggAtomArgs.at(i);
        if (const auto* var = as<ast::Variable>(arg)) {
            valueIndex->addVarReference(var->getName(), aggLoc.identifier, i);
        }
    }
}

void ClauseTranslator::indexAggregators(const ast::Clause& clause) {
    // Index aggregator bodies
    visit(clause, [&](const ast::Aggregator& agg) { indexAggregatorBody(agg); });

    // Add aggregator value introductions
    visit(clause, [&](const ast::BinaryConstraint& bc) {
        if (!isEqConstraint(bc.getBaseOperator())) return;
        const auto* lhs = as<ast::Variable>(bc.getLHS());
        const auto* rhs = as<ast::Aggregator>(bc.getRHS());
        if (lhs == nullptr || rhs == nullptr) return;
        valueIndex->addVarReference(lhs->getName(), valueIndex->getGeneratorLoc(*rhs));
    });
}

void ClauseTranslator::indexMultiResultFunctors(const ast::Clause& clause) {
    // Add multi-result functor value introductions
    visit(clause, [&](const ast::BinaryConstraint& bc) {
        if (!isEqConstraint(bc.getBaseOperator())) return;
        const auto* lhs = as<ast::Variable>(bc.getLHS());
        const auto* rhs = as<ast::IntrinsicFunctor>(bc.getRHS());
        if (lhs == nullptr || rhs == nullptr) return;
        if (!ast::analysis::FunctorAnalysis::isMultiResult(*rhs)) return;
        valueIndex->addVarReference(lhs->getName(), valueIndex->getGeneratorLoc(*rhs));
    });
}

void ClauseTranslator::indexGenerators(const ast::Clause& clause) {
    // generators must be indexed in topological order according to
    // dependencies between them.
    // see issue #2416

    std::map<std::string, const ast::Argument*> varGenerator;

    visit(clause, [&](const ast::BinaryConstraint& bc) {
        if (!isEqConstraint(bc.getBaseOperator())) return;
        const auto* lhs = as<ast::Variable>(bc.getLHS());
        const ast::Argument* rhs = as<ast::IntrinsicFunctor>(bc.getRHS());
        if (rhs == nullptr) {
            rhs = as<ast::Aggregator>(bc.getRHS());
        } else {
            if (!ast::analysis::FunctorAnalysis::isMultiResult(*as<ast::IntrinsicFunctor>(rhs))) return;
        }
        if (lhs == nullptr || rhs == nullptr) return;
        varGenerator[lhs->getName()] = rhs;
    });

    // all the generators in the clause
    std::vector<const ast::Argument*> generators;

    // 'predecessor' mapping from a generator to the generators that must
    // evaluate before.
    std::multimap<const ast::Argument*, const ast::Argument*> dependencies;

    // harvest generators and dependencies
    visit(clause, [&](const ast::Argument& arg) {
        if (const ast::IntrinsicFunctor* func = as<ast::IntrinsicFunctor>(arg)) {
            if (ast::analysis::FunctorAnalysis::isMultiResult(*func)) {
                generators.emplace_back(func);
                visit(func, [&](const ast::Variable& use) {
                    if (varGenerator.count(use.getName()) > 0) {
                        dependencies.emplace(func, varGenerator.at(use.getName()));
                    }
                });
            }
        } else if (const ast::Aggregator* agg = as<ast::Aggregator>(arg)) {
            generators.emplace_back(agg);
            visit(agg, [&](const ast::Variable& use) {
                if (varGenerator.count(use.getName()) > 0) {
                    dependencies.emplace(agg, varGenerator.at(use.getName()));
                }
            });
        }
    });

    // the set of already indexed generators
    std::set<const ast::Argument*> indexed;
    // the recursion stack to detect a cycle in the depth-first traversal
    std::set<const ast::Argument*> recStack;

    // recursive depth-first traversal, perform a post-order indexing of genertors.
    const std::function<void(const ast::Argument*)> dfs = [&](const ast::Argument* reached) {
        if (indexed.count(reached)) {
            return;
        }

        if (!recStack.emplace(reached).second) {
            // cycle detected
            fatal("cyclic dependency");
        }

        auto range = dependencies.equal_range(reached);
        for (auto it = range.first; it != range.second; ++it) {
            if (it->second == reached) {
                continue;  // ignore self-dependency
            }
            dfs(it->second);
        }

        // index this generator
        indexGenerator(*reached);

        indexed.insert(reached);
        recStack.erase(reached);
    };

    // topological sorting by depth-first search
    for (const ast::Argument* root : generators) {
        dfs(root);
    }
}

void ClauseTranslator::indexClause(const ast::Clause& clause) {
    indexAtoms(clause);
    indexGenerators(clause);
    indexAggregators(clause);
    indexMultiResultFunctors(clause);
}

}  // namespace souffle::ast2ram::seminaive
