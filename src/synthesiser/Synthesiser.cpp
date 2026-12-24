/**
 * Souffle - A Datalog Compiler
 * Copyright (c) 2013, 2015, Oracle and/or its affiliates. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file Synthesiser.cpp
 *
 * Implementation of the C++ synthesiser for RAM programs.
 *
 ***********************************************************************/

#include "synthesiser/Synthesiser.h"
#include "AggregateOp.h"
#include "FunctorOps.h"
#include "GenDb.h"
#include "Global.h"
#include "RelationTag.h"
#include "config.h"
#include "ram/AbstractParallel.h"
#include "ram/Aggregate.h"
#include "ram/Aggregator.h"
#include "ram/AutoIncrement.h"
#include "ram/Break.h"
#include "ram/Call.h"
#include "ram/Clear.h"
#include "ram/Condition.h"
#include "ram/Conjunction.h"
#include "ram/Constraint.h"
#include "ram/DebugInfo.h"
#include "ram/EmptinessCheck.h"
#include "ram/PlanChoice.h"
#include "ram/Erase.h"
#include "ram/GuardedInsert.h"
#include "ram/ExistenceCheck.h"
#include "ram/Exit.h"
#include "ram/Expression.h"
#include "ram/False.h"
#include "ram/Filter.h"
#include "ram/FloatConstant.h"
#include "ram/IO.h"
#include "ram/IfExists.h"
#include "ram/IndexAggregate.h"
#include "ram/IndexIfExists.h"
#include "ram/IndexScan.h"
#include "ram/Insert.h"
#include "ram/IntrinsicAggregator.h"
#include "ram/IntrinsicOperator.h"
#include "ram/LogRelationTimer.h"
#include "ram/LogSize.h"
#include "ram/LogTimer.h"
#include "ram/Loop.h"
#include "ram/MergeExtend.h"
#include "ram/Negation.h"
#include "ram/NestedIntrinsicOperator.h"
#include "ram/NestedOperation.h"
#include "ram/Node.h"
#include "ram/Operation.h"
#include "ram/PackRecord.h"
#include "ram/Parallel.h"
#include "ram/ParallelAggregate.h"
#include "ram/ParallelIfExists.h"
#include "ram/ParallelIndexAggregate.h"
#include "ram/ParallelIndexIfExists.h"
#include "ram/ParallelIndexScan.h"
#include "ram/ParallelScan.h"
#include "ram/Program.h"
#include "ram/ProvenanceExistenceCheck.h"
#include "ram/Query.h"
#include "ram/Relation.h"
#include "ram/RelationOperation.h"
#include "ram/RelationSize.h"
#include "ram/Scan.h"
#include "ram/Sequence.h"
#include "ram/SignedConstant.h"
#include "ram/Statement.h"
#include "ram/Variable.h"
#include "ram/SubroutineArgument.h"
#include "ram/SubroutineReturn.h"
#include "ram/BinRelationStatement.h"
#include "ram/RelationStatement.h"
#include "ram/Swap.h"
#include "ram/TranslationUnit.h"
#include "ram/True.h"
#include "ram/TupleElement.h"
#include "ram/TupleOperation.h"
#include "ram/UndefValue.h"
#include "ram/UnpackRecord.h"
#include "ram/UnsignedConstant.h"
#include "ram/UserDefinedAggregator.h"
#include "ram/UserDefinedOperator.h"
#include "ram/analysis/Index.h"
#include "ram/utility/BatchSkip.h"
#include "ram/utility/Utils.h"
#include "ram/utility/Visitor.h"
#include "souffle/BinaryConstraintOps.h"
#include "souffle/RamTypes.h"
#include "souffle/TypeAttribute.h"
#include "souffle/utility/ContainerUtil.h"
#include "souffle/utility/FileUtil.h"
#include "souffle/utility/MiscUtil.h"
#include "souffle/utility/StreamUtil.h"
#include "souffle/utility/StringUtil.h"
#include "souffle/utility/json11.h"
#include "souffle/utility/tinyformat.h"
#include "synthesiser/GenDb.h"
#include "synthesiser/Relation.h"
#include "synthesiser/Utils.h"
#include <algorithm>
#include <cassert>
#include <cctype>
#include <cstdlib>
#include <iostream>
#include <functional>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <tuple>
#include <type_traits>
#include <typeinfo>
#include <utility>
#include <vector>

namespace souffle::synthesiser {

using json11::Json;
using ram::analysis::IndexAnalysis;
using namespace ram;
using namespace stream_write_qualified_char_as_number;

/** Lookup frequency counter */
unsigned Synthesiser::lookupFreqIdx(const std::string& txt) {
    static unsigned ctr;
    auto pos = idxMap.find(txt);
    if (pos == idxMap.end()) {
        return idxMap[txt] = ctr++;
    } else {
        return idxMap[txt];
    }
}

/** Lookup frequency counter */
std::size_t Synthesiser::lookupReadIdx(const std::string& txt) {
    std::string modifiedTxt = txt;
    std::replace(modifiedTxt.begin(), modifiedTxt.end(), '-', '.');
    static unsigned counter;
    auto pos = neIdxMap.find(modifiedTxt);
    if (pos == neIdxMap.end()) {
        return neIdxMap[modifiedTxt] = counter++;
    } else {
        return neIdxMap[modifiedTxt];
    }
}

/** Convert RAM identifier */
const std::string Synthesiser::convertRamIdent(const std::string& name) {
    auto it = identifiers.find(name);
    if (it != identifiers.end()) {
        return it->second;
    }
    std::string id = uniqueCppIdent(name);
    identifiers.insert(std::make_pair(name, id));
    return id;
}

const std::string Synthesiser::convertStratumIdent(const std::string& name) {
    return convertRamIdent(name);
}

/** The size of the relation in the named variable; with the size check on, its B-tree counts are checked first */
static std::string relSizeExpr(const std::string& relName) {
    return "souffle::checkedSize(*" + relName + ", \"" + relName + "\")";
}

/** Get relation name */
const std::string Synthesiser::getRelationName(const ram::Relation& rel) {
    return "rel_" + convertRamIdent(rel.getName());
}

const std::string Synthesiser::getRelationName(const ram::Relation* rel) {
    return "rel_" + convertRamIdent(rel->getName());
}

/** Get context name */
const std::string Synthesiser::getOpContextName(const ram::Relation& rel) {
    return getRelationName(rel) + "_op_ctxt";
}

/** Get relation type struct */
void Synthesiser::generateRelationTypeStruct(GenDb& db, Own<Relation> relationType) {
    std::string name = relationType->getTypeName();
    // If this type has been generated already, use the cached version
    if (typeCache.find(name) != typeCache.end()) {
        return;
    }
    typeCache.insert(name);

    // Generate the type struct for the relation
    relationType->generateTypeStruct(db);
}

/** Get referenced relations */
ram::RelationSet Synthesiser::getReferencedRelations(const Operation& op) {
    ram::RelationSet res;
    visit(op, [&](const Node& node) {
        if (auto scan = as<RelationOperation>(node)) {
            res.insert(lookup(scan->getRelation()));
        } else if (auto agg = as<Aggregate>(node)) {
            res.insert(lookup(agg->getRelation()));
        } else if (auto exists = as<ExistenceCheck>(node)) {
            res.insert(lookup(exists->getRelation()));
        } else if (auto provExists = as<ProvenanceExistenceCheck>(node)) {
            res.insert(lookup(provExists->getRelation()));
        } else if (auto insert = as<Insert>(node)) {
            res.insert(lookup(insert->getRelation()));
        }
    });
    return res;
}

std::optional<std::size_t> Synthesiser::compileRegex(const std::string& pattern) {
    auto i = regexes.find(pattern);
    if (i != regexes.end()) {
        return i->second;
    }
    try {
        const std::regex regex(pattern);
        std::size_t index = regexes.size();
        return regexes.emplace(pattern, index).first->second;
    } catch (const std::exception&) {
        std::cerr << "warning: wrong pattern provided \"" << pattern << "\"\n";
        return std::nullopt;
    }
}

/// Return the C++ string raw literal sequence for the given string.
std::string raw_str(const std::string& str) {
    if (str.find(")_\"") == std::string::npos) {
        // by default, use the shortest possible delimiter.
        return "R\"_(" + str + ")_\"";
    } else {
        // when the input string contains the shortest possible ending sequence, we
        // generate a delimiter based on the string hash value, that is statically
        // very unlikely to appear in the string.
        std::size_t h = std::hash<std::string>{}(str);
        std::string delim = std::to_string(h);
        if (delim.size() > 16) {
            delim.resize(16);
        }
        assert(str.find(")" + delim + "\"") == std::string::npos);
        return "R\"" + delim + "(" + str + ")" + delim + "\"";
    }
}

namespace {
/** Whether the generated type of a relation has an O(1) size() (B-tree count or nullary) */
bool liveSizeCheap(const ram::Relation& rel) {
    if (rel.getAuxiliaryArity() > 0 || rel.isNullary()) {
        return true;
    }
    switch (rel.getRepresentation()) {
        case RelationRepresentation::BRIE:
        case RelationRepresentation::EQREL:
        case RelationRepresentation::SETLAYOUT:
        case RelationRepresentation::INFO: return false;
        default: return true;
    }
}

/** Live load/store events around one read or write of a relation (LiveStats.h) */
std::string liveIoScope(const char* kind, const std::string& rel, const std::string& ptr, bool cheapSize) {
    std::string code = "souffle::live::IoScope liveIo(\"";
    code += kind;
    code += "\", " + raw_str(rel) + ", ";
    if (cheapSize) {
        code += ptr + ", &souffle::live::sizeThunk<std::decay_t<decltype(*" + ptr + ")>>";
    } else {
        code += "nullptr, nullptr";
    }
    return code + ");\n";
}
}  // namespace

void Synthesiser::emitCode(std::ostream& out, const Statement& stmt) {
    class CodeEmitter : public ram::Visitor<void, Node const, std::ostream&> {
        using ram::Visitor<void, Node const, std::ostream&>::visit_;

    private:
        Synthesiser& synthesiser;
        Global& glb;
        IndexAnalysis* const isa = &synthesiser.getTranslationUnit().getAnalysis<IndexAnalysis>();

// macros to add comments to generated code for debugging
#ifndef PRINT_BEGIN_COMMENT
#define PRINT_BEGIN_COMMENT(os)                                          \
    if (glb.config().has("debug-report") || glb.config().has("verbose")) \
    os << "/* BEGIN " << __FUNCTION__ << " @" << __FILE__ << ":" << __LINE__ << " */\n"
#endif

#ifndef PRINT_END_COMMENT
#define PRINT_END_COMMENT(os)                                            \
    if (glb.config().has("debug-report") || glb.config().has("verbose")) \
    os << "/* END " << __FUNCTION__ << " @" << __FILE__ << ":" << __LINE__ << " */\n"
#endif

        // used to populate tuple literal init expressions
        std::function<void(std::ostream&, const Expression*)> rec;
        std::function<void(std::ostream&, const Expression*)> recWithDefault;

        std::ostringstream preamble;
        bool preambleIssued = false;
        bool innerSplitSite = false;  // visiting the body of a SplittingLoop (first inner range splits)

        // set while emitting the per-thread body of a rule of a RuleGroup: the name of its loop
        std::string groupLoopName;
        /** --autoplan: code of the cost sink of the query being emitted ("" if none) */
        std::string planSinkCode;
        /** --autoplan: round counters of the enclosing loops (innermost last) */
        std::vector<std::string> planRoundVars;

        /** The chooser site of a PlanChoice, as a reference cached in a function-local static */
        std::string planSiteCode(const PlanChoice& pc) {
            synthesiser.currentClass->addInclude("\"souffle/utility/AutoPlan.h\"");
            std::stringstream ss;
            ss << "souffle::autoplan::site(" << pc.getSite() << ", " << raw_str(pc.getLabel()) << ", "
               << pc.getLimit() << "ULL)";
            return ss.str();
        }

        /**
         * The cost sink of a query guarded by a PlanChoice: plan F (delta-first) if the choice is
         * positive, plan S if it is negated; "" if the query has no PlanChoice.
         */
        std::string planSinkFor(const Query& query) {
            std::set<const PlanChoice*> negated;
            visit(query, [&](const Negation& neg) {
                if (const auto* pc = as<PlanChoice>(neg.getOperand())) {
                    negated.insert(pc);
                }
            });
            std::string code;
            visit(query, [&](const PlanChoice& pc) {
                if (code.empty()) {
                    code = "[&]() { static auto& aps = " + planSiteCode(pc) + "; return aps.sink(" +
                           (negated.count(&pc) > 0 ? "false" : "true") + "); }()";
                }
            });
            return code;
        }

        /**
         * Batch skip of a query guarded by a PlanChoice: "if (<code>) " before its endQuery, so the
         * rule's bookkeeping counts only rounds where that plan was chosen (AutoPlan.h Site::counts);
         * "" if the query has no PlanChoice (or in the flip test mode, which has no sites).
         */
        std::string planBatchSkipGuard(const Query& query) {
            if (glb.config().get("autoplan") == "flip") return "";
            std::set<const PlanChoice*> negated;
            visit(query, [&](const Negation& neg) {
                if (const auto* pc = as<PlanChoice>(neg.getOperand())) {
                    negated.insert(pc);
                }
            });
            std::string code;
            const std::string round = planRoundVars.empty() ? "0" : planRoundVars.back();
            visit(query, [&](const PlanChoice& pc) {
                if (code.empty()) {
                    code = "if ([&]() { static auto& aps = " + planSiteCode(pc) + "; return aps.counts(" +
                           (negated.count(&pc) > 0 ? "false" : "true") + ", " + round + "); }()) ";
                }
            });
            return code;
        }

        // Per-thread insert buffers (souffle/datastructure/BulkInsert.h), decided per loop:
        // the inserts that push into a buffer, and the buffers to flush before each loop exit.
        std::map<const Insert*, std::string> bufferedInserts;

        /**
         * Query buffers of the rules of the RuleGroup being generated, serial rules and parallel
         * loops alike: query -> buffer name. The members that insert into one relation share one
         * buffer (its lanes are per thread). Such a buffer is declared before the group and
         * flushed after its parallel region. A
         * flush in the rule's task would run inside the region, while other rules of the group
         * may insert into the same relation; a bulk flush needs the relation to itself (it
         * bottom-up builds an empty index and replaces it), so their tuples were lost or the
         * build found the index no longer empty (evaluation/concurrent_rules under load).
         */
        std::map<const Query*, std::string> groupQueryBuffers;

        /** Depth of loops around the statement being generated. */
        int loopDepth = 0;

        /**
         * Split output: the locals of the generated function that the statement being generated
         * may use (type, name), innermost last. An outlined part takes them by reference.
         */
        std::vector<std::pair<std::string, std::string>> scopeLocals;
        /** Split output: outlined parts so far, and the extra source file being filled */
        std::size_t partCount = 0;
        int partFile = 0;
        std::size_t partFill = 0;

        /**
         * Emits the code that gen writes. In split output (synthesiser.outlineParts), code of at
         * least SPLIT_MIN bytes instead becomes a method part_N of the current class, called here
         * with the subroutine's arguments and the locals in scope. The methods go to extra source
         * files of about SPLIT_FILE bytes each, so that one very large stratum (the recursive
         * core of a points-to analysis) is compiled in parallel pieces. The code itself is the
         * same; gen must emit a self-contained statement (no break or return of the caller).
         * Statements that use a variable (locals of the generated function, e.g. the loop counter
         * of @iteration) stay in place.
         */
        /** Whether identifier name occurs in code (as a whole identifier) */
        static bool usesIdentifier(const std::string& code, const std::string& name) {
            auto ident = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
            for (auto pos = code.find(name); pos != std::string::npos; pos = code.find(name, pos + 1)) {
                const auto end = pos + name.size();
                if ((pos == 0 || !ident(code[pos - 1])) && (end == code.size() || !ident(code[end]))) {
                    return true;
                }
            }
            return false;
        }

        /** An extra parameter of an outlined part: its type, its name, and the argument of the call */
        struct PartParam {
            std::string type, name, arg;
        };

        void emitPart(const std::vector<const Node*>& stmts, const std::function<void(std::ostream&)>& gen,
                std::ostream& out, const std::vector<PartParam>& extra = {}, const std::string& prologue = "",
                bool inGroup = false) {
            bool usesVariable = false;
            for (const Node* stmt : stmts) {
                visit(*stmt, [&](const Variable&) { usesVariable = true; });
            }
            if (!synthesiser.outlineParts || usesVariable) {
                gen(out);
                return;
            }
            static constexpr std::size_t SPLIT_MIN = 1 << 10;
            static constexpr std::size_t SPLIT_FILE = 128 << 10;
            std::stringstream code;
            gen(code);
            std::string text = code.str();
            // the members of a rule group always: the group's own function stays small (GCC's
            // time grows faster than linearly with the size of one function)
            if (text.size() < SPLIT_MIN && !inGroup) {
                out << text;
                return;
            }
            GenFunction& fn = synthesiser.currentClass->addFunction(
                    "part_" + std::to_string(partCount++), Visibility::Private);
            fn.setRetType("void");
            fn.setNextArg("[[maybe_unused]] const std::vector<RamDomain>&", "args");
            fn.setNextArg("[[maybe_unused]] std::vector<RamDomain>&", "ret");
            std::vector<std::string> callArgs{"args", "ret"};
            for (const auto& [type, name] : scopeLocals) {
                // only the locals the code uses
                if (!usesIdentifier(text, name)) {
                    continue;
                }
                fn.setNextArg("[[maybe_unused]] " + type + "&", name);
                callArgs.push_back(name);
            }
            for (const auto& p : extra) {
                fn.setNextArg("[[maybe_unused]] " + p.type, p.name);
                callArgs.push_back(p.arg);
            }
            if (partFill > 0 && partFill + text.size() > SPLIT_FILE) {
                partFile++;
                partFill = 0;
            }
            fn.setPart(partFile);
            partFill += text.size();
            fn.body() << prologue << text;
            out << fn.getName() << "(" << join(callArgs, ", ") << ");\n";
        }
        std::map<const Exit*, std::vector<std::pair<std::string, std::string>>> flushBeforeExit;

        // Head checks (souffle/datastructure/HeadCheck.h): a Filter whose operation is a buffered
        // Insert of t into @new_R and whose condition has a conjunct NOT R(t), R not written before
        // the loop exit. Maps the filter to that conjunct.
        std::map<const Filter*, const ExistenceCheck*> headChecks;

        /** Feature switch: on unless --no-<name>; off with profiling and provenance. */
        bool bulkFeatureOn(const std::string& name) const {
            const auto& cfg = glb.config();
            return !cfg.has("no-" + name) && !cfg.has("profile") && !cfg.has("provenance");
        }

        /**
         * The statement that turns on the probe memo of rel's context in query (souffle::enableProbeMemo),
         * or "" if query writes rel (insert or erase) or the feature is off (on with --probe-memo).
         */
        std::string probeMemo(const Query& query, const ram::Relation& rel) const {
            const auto& cfg = glb.config();
            if (!cfg.has("probe-memo") || cfg.has("profile") || cfg.has("provenance")) {
                return "";
            }
            bool written = false;
            visit(query, [&](const Node& n) {
                if (const auto* ins = as<Insert>(n)) {
                    written = written || ins->getRelation() == rel.getName();
                } else if (const auto* er = as<Erase>(n)) {
                    written = written || er->getRelation() == rel.getName();
                }
            });
            if (written) {
                return "";
            }
            return "souffle::enableProbeMemo(" + synthesiser.getOpContextName(rel) + ");\n";
        }

        /** The conjuncts of a head-check filter and the position of its head check NOT R(t). */
        std::pair<std::vector<const Condition*>, std::size_t> splitHeadCheck(
                const Filter& filter, const ExistenceCheck* ex) const {
            std::vector<const Condition*> conds;
            flattenConjunction(filter.getCondition(), conds);
            std::size_t at = 0;
            while (at < conds.size()) {
                const auto* neg = as<Negation>(conds[at]);
                if (neg != nullptr && &neg->getOperand() == ex) {
                    break;
                }
                at++;
            }
            return {conds, at};
        }

        /** The tuple elements (tuple id, element) that the conjuncts after the head check read. */
        std::vector<std::pair<std::size_t, std::size_t>> headBatchExtras(
                const std::vector<const Condition*>& conds, std::size_t at) const {
            std::set<std::pair<std::size_t, std::size_t>> xs;
            for (std::size_t k = at + 1; k < conds.size(); k++) {
                visit(*conds[k], [&](const TupleElement& te) { xs.insert({te.getTupleId(), te.getElement()}); });
            }
            return {xs.begin(), xs.end()};
        }

        // head-check sites with a HeadBatch (SOUFFLE_HCK_BATCH): site -> number of its batch variable
        std::map<const Filter*, std::size_t> headBatchIds;

        /**
         * The HeadBatch declarations of the head-check sites of query, for a scope that holds the
         * thread's operation contexts (souffle/datastructure/HeadCheck.h): each batch checks its
         * candidates against R in interleaved passes, evaluates the conjuncts after the head check
         * from the tuple elements saved with each candidate, and pushes the survivors; it checks its
         * last candidates when the scope ends. "" with --no-head-batch.
         */
        std::string headBatches(const Query& query) {
            if (!bulkFeatureOn("head-check") || !bulkFeatureOn("head-batch")) {
                return "";
            }
            std::stringstream o;
            visit(query, [&](const Filter& filter) {
                auto hc = headChecks.find(&filter);
                if (hc == headChecks.end()) {
                    return;
                }
                const auto* ins = as<Insert>(&filter.getOperation());
                const auto* rel = synthesiser.lookup(hc->second->getRelation());
                const auto* target = synthesiser.lookup(ins->getRelation());
                const std::size_t id = headBatchIds.emplace(&filter, headBatchIds.size()).first->second;
                auto [conds, at] = splitHeadCheck(filter, hc->second);
                const auto xs = headBatchExtras(conds, at);
                const std::string tupleT = "Tuple<RamDomain," + std::to_string(target->getArity()) + ">";
                const std::string extraT = "std::array<RamDomain," + std::to_string(xs.size()) + ">";
                const std::string relName = synthesiser.getRelationName(rel);
                o << "[[maybe_unused]] auto hb_" << id << " = souffle::hck::makeHeadBatch<" << tupleT << ","
                  << extraT << ">([&](const " << tupleT << "* hbT, [[maybe_unused]] const " << extraT
                  << "* hbX, bool* hbIn, std::size_t hbN) {\n";
                o << relName << "->containsBatch(hbT, hbN, hbIn, READ_OP_CONTEXT("
                  << synthesiser.getOpContextName(*rel) << "));\n";
                o << "for (std::size_t hbI = 0; hbI < hbN; hbI++) {\n";
                o << "if (hbIn[hbI]) continue;\n";
                // the conjuncts read envK[e]: local copies of the saved elements under the same names
                std::map<std::size_t, std::size_t> width;
                for (const auto& [t, e] : xs) {
                    width[t] = std::max(width[t], e + 1);
                }
                for (const auto& [t, w] : width) {
                    o << "Tuple<RamDomain," << w << "> env" << t << "{};\n";
                }
                for (std::size_t j = 0; j < xs.size(); j++) {
                    o << "env" << xs[j].first << "[" << xs[j].second << "] = hbX[hbI][" << j << "];\n";
                }
                o << "if (";
                if (at + 1 >= conds.size()) {
                    o << "true";
                }
                for (std::size_t k = at + 1; k < conds.size(); k++) {
                    o << (k == at + 1 ? "(" : " && (");
                    dispatch(*conds[k], o);
                    o << ")";
                }
                o << ") " << bufferedInserts.at(ins) << ".pushChecked(hbT[hbI]);\n";
                o << "}\n";
                o << "});\n";
            });
            return o.str();
        }

        bool bulkCapable(const ram::Relation& rel) const {
            return Relation::getSynthesiserRelation(rel, isa->getIndexSelection(rel.getName()))
                    ->supportsBulkInsert();
        }

        /**
         * Relations referenced by node other than as the target of a plain Insert (reads),
         * and the targets of plain Inserts. Sets nested to true if node contains a loop,
         * an exit or a call.
         */
        static void collectRelationUses(
                const Node& node, std::set<std::string>& reads, std::set<std::string>& inserts, bool& nested) {
            visit(node, [&](const Node& n) {
                if (const auto* ins = as<Insert>(n)) {
                    // a guarded insert reads its relation (existence checks), unless it is in
                    // claim form: that one checks its key set only, which is safe to share
                    const auto* gi = as<GuardedInsert>(ins);
                    if (gi != nullptr && !gi->isClaim()) {
                        reads.insert(ins->getRelation());
                    } else {
                        inserts.insert(ins->getRelation());
                    }
                } else if (const auto* op = as<RelationOperation>(n)) {
                    reads.insert(op->getRelation());
                } else if (const auto* er = as<Erase>(n)) {
                    reads.insert(er->getRelation());
                } else if (const auto* ex = as<AbstractExistenceCheck>(n)) {
                    reads.insert(ex->getRelation());
                } else if (const auto* em = as<EmptinessCheck>(n)) {
                    reads.insert(em->getRelation());
                } else if (const auto* pc = as<PlanChoice>(n)) {
                    reads.insert(pc->getRelation());
                    reads.insert(pc->getOuterRelation());
                } else if (const auto* sz = as<RelationSize>(n)) {
                    reads.insert(sz->getRelation());
                } else if (const auto* rs = as<RelationStatement>(n)) {
                    reads.insert(rs->getRelation());
                } else if (const auto* bs = as<BinRelationStatement>(n)) {
                    reads.insert(bs->getFirstRelation());
                    reads.insert(bs->getSecondRelation());
                } else if (isA<Loop>(n) || isA<Exit>(n) || isA<Call>(n)) {
                    nested = true;
                }
            });
        }

        static void flattenSequence(const Statement& stmt, std::vector<const Statement*>& out) {
            if (const auto* seq = as<Sequence>(stmt)) {
                for (const auto* cur : seq->getStatements()) {
                    flattenSequence(*cur, out);
                }
            } else {
                out.push_back(&stmt);
            }
        }

        /**
         * Choose the relations of a loop whose rule inserts go to per-thread buffers: temporary
         * relations (new) with a bulk-capable type that the statements before the first exit of
         * the loop body only insert into (plain Insert), never read. Their buffers are flushed
         * right before that exit, so every later read sees all tuples.
         * Returns (relation name, buffer name, arity) of each chosen relation.
         */
        std::vector<std::tuple<std::string, std::string, std::size_t>> planInsertBuffers(const Loop& loop) {
            std::vector<std::tuple<std::string, std::string, std::size_t>> chosen;
            if (!bulkFeatureOn("insert-buffers")) {
                return chosen;
            }
            std::vector<const Statement*> body;
            flattenSequence(loop.getBody(), body);
            std::size_t exitPos = 0;
            while (exitPos < body.size() && !isA<Exit>(body[exitPos])) {
                exitPos++;
            }
            if (exitPos == body.size()) {
                return chosen;
            }
            std::set<std::string> reads;
            std::set<std::string> inserts;
            bool nested = false;
            for (std::size_t i = 0; i < exitPos; i++) {
                collectRelationUses(*body[i], reads, inserts, nested);
            }
            if (nested) {
                return chosen;
            }
            std::set<std::string> buffered;
            for (const auto& name : inserts) {
                const auto* rel = synthesiser.lookup(name);
                if (contains(reads, name) || !rel->isTemp() || !bulkCapable(*rel)) {
                    continue;
                }
                buffered.insert(name);
                chosen.emplace_back(name, "buf_" + synthesiser.getRelationName(rel), rel->getArity());
            }
            if (chosen.empty()) {
                return chosen;
            }
            for (std::size_t i = 0; i < exitPos; i++) {
                visit(*body[i], [&](const Insert& ins) {
                    const auto* gi = as<GuardedInsert>(&ins);
                    if ((gi == nullptr || gi->isClaim()) && contains(buffered, ins.getRelation())) {
                        bufferedInserts[&ins] = "buf_" + synthesiser.getRelationName(synthesiser.lookup(ins.getRelation()));
                    }
                });
            }
            planHeadChecks(body, exitPos);
            auto& flushes = flushBeforeExit[as<Exit>(body[exitPos])];
            for (const auto& [name, buf, arity] : chosen) {
                flushes.emplace_back(synthesiser.getRelationName(synthesiser.lookup(name)), buf);
            }
            return chosen;
        }

        /**
         * Query buffer: a query outside of loops with a single scan of one relation (filters
         * only, no join, aggregate or nested tuple operation) whose plain inserts all go to one
         * bulk-capable relation that the query does not read. Its tuples go to per-thread
         * buffers and are inserted by one bulk flush after the query (bottom-up build if the
         * relation is empty), not one by one into the shared indexes. The buffer holds at most
         * one tuple per scanned tuple. Returns (relation name, buffer name, arity) or nothing.
         */
        std::optional<std::tuple<std::string, std::string, std::size_t>> planQueryBuffer(const Query& query) {
            if (loopDepth != 0 || !bulkFeatureOn("query-buffers")) {
                return std::nullopt;
            }
            std::size_t tupleOps = 0;
            bool relOp = false;
            visit(query, [&](const TupleOperation& op) {
                tupleOps++;
                relOp = isA<Scan>(&op) || isA<ParallelScan>(&op) || isA<IndexScan>(&op) || isA<ParallelIndexScan>(&op);
            });
            if (tupleOps != 1 || !relOp) {
                return std::nullopt;
            }
            std::set<std::string> reads;
            std::set<std::string> inserts;
            bool nested = false;
            collectRelationUses(query, reads, inserts, nested);
            if (nested || inserts.size() != 1) {
                return std::nullopt;
            }
            const std::string& name = *inserts.begin();
            const auto* rel = synthesiser.lookup(name);
            if (contains(reads, name) || !bulkCapable(*rel)) {
                return std::nullopt;
            }
            bool guarded = false;
            visit(query, [&](const Insert& ins) { guarded = guarded || isA<GuardedInsert>(&ins); });
            if (guarded) {
                return std::nullopt;
            }
            return std::make_tuple(name, "qbuf_" + synthesiser.getRelationName(rel), rel->getArity());
        }

        static void flattenConjunction(const Condition& c, std::vector<const Condition*>& out) {
            if (const auto* conj = as<Conjunction>(c)) {
                flattenConjunction(conj->getLHS(), out);
                flattenConjunction(conj->getRHS(), out);
            } else {
                out.push_back(&c);
            }
        }

        /**
         * Find the head checks of the statements before the loop exit (body[0..exitPos)): filters
         * around a buffered insert of t with a conjunct NOT R(t), where no statement before the exit
         * writes R, so R stays unchanged until the buffer is flushed.
         */
        void planHeadChecks(const std::vector<const Statement*>& body, std::size_t exitPos) {
            if (!bulkFeatureOn("head-check")) {
                return;
            }
            std::set<std::string> written;
            for (std::size_t i = 0; i < exitPos; i++) {
                visit(*body[i], [&](const Node& n) {
                    if (const auto* ins = as<Insert>(n)) {
                        written.insert(ins->getRelation());
                    } else if (const auto* er = as<Erase>(n)) {
                        written.insert(er->getRelation());
                    } else if (const auto* rs = as<RelationStatement>(n)) {
                        written.insert(rs->getRelation());
                    } else if (const auto* bs = as<BinRelationStatement>(n)) {
                        written.insert(bs->getFirstRelation());
                        written.insert(bs->getSecondRelation());
                    }
                });
            }
            for (std::size_t i = 0; i < exitPos; i++) {
                visit(*body[i], [&](const Filter& filter) {
                    const auto* ins = as<Insert>(&filter.getOperation());
                    // not a guarded insert: a checked push would skip its guard
                    if (ins == nullptr || isA<GuardedInsert>(ins) || bufferedInserts.count(ins) == 0) {
                        return;
                    }
                    const auto values = ins->getValues();
                    std::vector<const Condition*> conds;
                    flattenConjunction(filter.getCondition(), conds);
                    for (const auto* c : conds) {
                        const auto* neg = as<Negation>(c);
                        if (neg == nullptr) {
                            continue;
                        }
                        // only the check against the target's own full relation (insert into
                        // @new_R, NOT R(t)): the buffer's checks and its recent-push filter assume
                        // that every head check of the buffer asks the same relation
                        const auto* ex = as<ExistenceCheck>(&neg->getOperand());
                        if (ex == nullptr || typeid(*ex) != typeid(ExistenceCheck) ||
                                ins->getRelation() != "@new_" + ex->getRelation() ||
                                contains(written, ex->getRelation())) {
                            continue;
                        }
                        const auto exValues = ex->getValues();
                        if (exValues.size() != values.size() || !isa->isTotalSignature(ex)) {
                            continue;
                        }
                        bool same = true;
                        for (std::size_t k = 0; k < values.size() && same; k++) {
                            same = !isUndefValue(values[k]) && *values[k] == *exValues[k];
                        }
                        if (!same || !bulkCapable(*synthesiser.lookup(ex->getRelation()))) {
                            continue;
                        }
                        headChecks[&filter] = ex;
                        break;
                    }
                });
            }
        }

        /**
         * A query that copies every tuple of one relation into another (FOR t IN src INSERT
         * (t.0, .., t.n) INTO dst), both of a bulk-capable type: returns (dst, src) names.
         */
        std::optional<std::pair<std::string, std::string>> matchMerge(const Query& query) const {
            if (!bulkFeatureOn("partitioned-merge")) {
                return std::nullopt;
            }
            return matchCopy(query, true);
        }

        /**
         * A query that copies every tuple of one relation into a set-layout relation: returns
         * (dst, src) names. Such a copy is the merge of @new into the full relation, the round
         * boundary of the set layout (docs/set-layout.md).
         */
        std::optional<std::pair<std::string, std::string>> matchSetLayoutMerge(const Query& query) const {
            return matchCopy(query, false);
        }

        /**
         * FOR t IN src INSERT (t.0, .., t.n) INTO dst of any relations: a merge that runs as an ordinary
         * query but may still sit in a run of merges, swaps and clears (emitMergeRun keeps it in order).
         */
        bool plainCopy(const Query& query) const {
            return matchCopy(query, false, true).has_value();
        }

        /** FOR t IN src INSERT (t.0, .., t.n) INTO dst; bulk: both bulk-capable, else: dst set layout */
        std::optional<std::pair<std::string, std::string>> matchCopy(
                const Query& query, bool bulk, bool anyRelations = false) const {
            const Operation* op = &query.getOperation();
            if (typeid(*op) != typeid(Scan) && typeid(*op) != typeid(ParallelScan)) {
                return std::nullopt;
            }
            const auto* scan = as<Scan>(op);
            const auto* ins = as<Insert>(&scan->getOperation());
            if (ins == nullptr || typeid(*ins) != typeid(Insert) || ins->getRelation() == scan->getRelation()) {
                return std::nullopt;
            }
            const auto* src = synthesiser.lookup(scan->getRelation());
            const auto* dst = synthesiser.lookup(ins->getRelation());
            const auto values = ins->getValues();
            if (src->getArity() != dst->getArity() || values.size() != dst->getArity()) {
                return std::nullopt;
            }
            for (std::size_t i = 0; i < values.size(); i++) {
                const auto* te = as<TupleElement>(values[i]);
                if (te == nullptr || te->getTupleId() != scan->getTupleId() || te->getElement() != i) {
                    return std::nullopt;
                }
            }
            if (anyRelations) {
                return std::make_pair(synthesiser.getRelationName(dst), synthesiser.getRelationName(src));
            }
            if (bulk && (!bulkCapable(*src) || !bulkCapable(*dst))) {
                return std::nullopt;
            }
            if (!bulk && dst->getRepresentation() != RelationRepresentation::SETLAYOUT) {
                return std::nullopt;
            }
            return std::make_pair(synthesiser.getRelationName(dst), synthesiser.getRelationName(src));
        }

        // -- batch skip (souffle/datastructure/BatchSkip.h, docs/batch-skip.md) --

        struct BatchSkipPlan {
            std::string field;
            ram::batchskip::Match m;
            std::size_t routeArity = 0;
            std::string fpTable;  // edge-delta version: FpTable field of the rule's full payload sets, or empty
        };

        /** Fingerprint table of a rule (souffle::batchskip::FpTable, docs/batch-skip.md). */
        struct FpTablePlan {
            std::string field;      // FpTable member
            std::string ruleField;  // the rule's Rule member
            std::string label;      // rule label for the statistics
            std::string deltaRel;   // C++ name of the payload relation's delta, empty if the loop does not change it
            std::vector<std::size_t> route, payload;  // payload relation columns
        };
        std::vector<FpTablePlan> fpTablePlans;  // of the loop planned last

        /**
         * Whether an edge-delta version may read its full payload sets from a fingerprint table: the
         * payload relation is a plain B-tree relation and the lookup binds exactly the route columns,
         * each by one value.
         */
        bool fpTableLookupOk(const ram::batchskip::Match& m) const {
            if (m.outerIsPayload || ram::batchskip::isDeltaRelation(m.payloadRel) ||
                    ram::batchskip::isNewRelation(m.payloadRel)) {
                return false;
            }
            const ram::Relation* rel = synthesiser.lookup(m.payloadRel);
            if (rel->getRepresentation() == RelationRepresentation::SETLAYOUT || !bulkCapable(*rel)) {
                return false;
            }
            const auto lo = m.inner->getRangePattern().first;
            const auto hi = m.inner->getRangePattern().second;
            if (lo.size() != m.payloadArity || hi.size() != m.payloadArity) {
                return false;
            }
            for (std::size_t c = 0; c < m.payloadArity; c++) {
                const bool inRoute = contains(m.payloadRoute, c);
                const bool bl = !isUndefValue(lo[c]);
                const bool bh = !isUndefValue(hi[c]);
                if (bl != inRoute || bh != inRoute || (inRoute && !(*lo[c] == *hi[c]))) {
                    return false;
                }
            }
            return true;
        }

        /**
         * How the loop changes relation rel: 0 never, 1 only by copying @new_rel into it with a
         * swap of @delta_rel and @new_rel (semi-naive), 2 otherwise.
         */
        static int loopChanges(const Loop& loop, const std::string& rel) {
            bool written = false, other = false, swapped = false;
            const std::string newRel = "@new_" + rel;
            const std::string deltaRel = "@delta_" + rel;
            visit(loop.getBody(), [&](const Query& q) {
                bool writes = false;
                visit(q, [&](const Insert& ins) { writes = writes || ins.getRelation() == rel; });
                if (!writes) {
                    return;
                }
                written = true;
                // FOR t IN @new_rel INSERT (t.0, .., t.n) INTO rel, nothing else
                const Operation* op = &q.getOperation();
                const auto* scan = as<Scan>(op);
                const auto* ins = scan != nullptr ? as<Insert>(&scan->getOperation()) : nullptr;
                bool copy = scan != nullptr && (typeid(*op) == typeid(Scan) || typeid(*op) == typeid(ParallelScan)) &&
                            scan->getRelation() == newRel && ins != nullptr && typeid(*ins) == typeid(Insert) &&
                            ins->getRelation() == rel;
                if (copy) {
                    const auto values = ins->getValues();
                    for (std::size_t i = 0; i < values.size() && copy; i++) {
                        const auto* te = as<TupleElement>(values[i]);
                        copy = te != nullptr && te->getTupleId() == scan->getTupleId() && te->getElement() == i;
                    }
                }
                other = other || !copy;
            });
            visit(loop.getBody(), [&](const MergeExtend& me) {
                other = other || me.getTargetRelation() == rel || me.getSourceRelation() == rel;
            });
            visit(loop.getBody(), [&](const Clear& c) { other = other || c.getRelation() == rel; });
            visit(loop.getBody(), [&](const Swap& sw) {
                if (sw.getFirstRelation() == rel || sw.getSecondRelation() == rel) {
                    other = true;
                }
                if ((sw.getFirstRelation() == deltaRel && sw.getSecondRelation() == newRel) ||
                        (sw.getFirstRelation() == newRel && sw.getSecondRelation() == deltaRel)) {
                    swapped = true;
                }
            });
            if (!written) {
                return other ? 2 : 0;
            }
            return (other || !swapped) ? 2 : 1;
        }
        std::map<const Query*, BatchSkipPlan> batchSkipPlans;
        std::size_t batchSkipCounter = 0;

        static std::string joinCols(const std::vector<std::size_t>& v) {
            std::stringstream ss;
            ss << "(";
            for (std::size_t i = 0; i < v.size(); i++) {
                ss << (i ? "," : "") << v[i];
            }
            ss << ")";
            return ss.str();
        }

        static std::string firstLine(const std::string& msg) {
            auto nl = msg.find('\n');
            return nl == std::string::npos ? msg : msg.substr(0, nl);
        }

        /** first line of a rule message and its source location (the last line) */
        static std::string ruleLabel(const std::string& msg) {
            auto last = msg.rfind('\n');
            return firstLine(msg) + (last == std::string::npos ? std::string() : " " + msg.substr(last + 1));
        }

        static std::string baseRelName(const std::string& name) {
            for (const std::string p : {"@delta_", "@new_"}) {
                if (name.rfind(p, 0) == 0) {
                    return name.substr(p.size());
                }
            }
            return name;
        }

        bool batchSkipRelationOk(const std::string& name) const {
            const auto* rel = synthesiser.lookup(name);
            return rel->getAuxiliaryArity() == 0 && rel->getArity() > 0 &&
                   rel->getRepresentation() != RelationRepresentation::BTREE_DELETE &&
                   rel->getRepresentation() != RelationRepresentation::INFO;
        }

        /**
         * Find the queries of a loop that qualify for batch skip. Versions of one rule (same debug
         * message) share one state object, so they must agree on the payload and edge atoms; the
         * key is the union of the key columns of the versions.
         * Returns (field name, rule message) of each state object.
         */
        std::vector<std::pair<std::string, std::string>> planBatchSkip(const Loop& loop) {
            std::vector<std::pair<std::string, std::string>> fields;
            fpTablePlans.clear();
            if (!bulkFeatureOn("batch-skip")) {
                return fields;
            }
            const bool rep = std::getenv("SOUFFLE_BATCH_SKIP_REPORT") != nullptr;
            auto arityOf = [&](const std::string& name) { return synthesiser.lookup(name)->getArity(); };
            std::map<std::string, std::vector<std::pair<const Query*, ram::batchskip::Match>>> byRule;
            std::vector<std::string> order;
            visit(loop.getBody(), [&](const DebugInfo& dbg) {
                const auto* q = as<Query>(dbg.getStatement());
                if (q == nullptr) {
                    return;
                }
                std::string why;
                auto m = ram::batchskip::analyse(*q, arityOf, why);
                if (m && !(batchSkipRelationOk(m->payloadRel) && batchSkipRelationOk(m->edgeRel) &&
                                 batchSkipRelationOk(m->headRel))) {
                    m.reset();
                    why = "relation representation not supported";
                }
                if (rep) {
                    std::cerr << "batch-skip: " << ruleLabel(dbg.getMessage()) << "\n  ";
                    if (m) {
                        std::cerr << "version ok: outer " << (m->outerIsPayload ? "P" : "E") << " P=" << m->payloadRel
                                  << joinCols(m->payloadRoute) << " payload" << joinCols(m->payloadCols)
                                  << " E=" << m->edgeRel << joinCols(m->edgeRoute) << " key"
                                  << joinCols(m->keyCols) << "\n";
                    } else {
                        std::cerr << "version refused: " << why << "\n";
                    }
                }
                if (m) {
                    if (!contains(byRule, dbg.getMessage())) {
                        order.push_back(dbg.getMessage());
                    }
                    byRule[dbg.getMessage()].emplace_back(q, std::move(*m));
                }
            });
            for (const auto& msg : order) {
                auto& versions = byRule[msg];
                // signature of the (P, E) choice; keep the most common one
                auto sig = [&](const ram::batchskip::Match& m) {
                    std::vector<std::pair<std::size_t, std::size_t>> pairs;
                    for (std::size_t i = 0; i < m.payloadRoute.size(); i++) {
                        pairs.emplace_back(m.payloadRoute[i], m.edgeRoute[i]);
                    }
                    std::sort(pairs.begin(), pairs.end());
                    std::stringstream ss;
                    ss << baseRelName(m.payloadRel) << "|" << baseRelName(m.edgeRel) << "|"
                       << joinCols(m.payloadCols);
                    for (auto [a, b] : pairs) {
                        ss << a << "=" << b << ";";
                    }
                    return ss.str();
                };
                std::map<std::string, std::size_t> count;
                for (const auto& v : versions) {
                    count[sig(v.second)]++;
                }
                std::string best;
                std::size_t bestN = 0;
                for (const auto& v : versions) {
                    const auto c = count[sig(v.second)];
                    if (c > bestN) {
                        bestN = c;
                        best = sig(v.second);
                    }
                }
                std::set<std::size_t> keys;
                for (const auto& v : versions) {
                    if (sig(v.second) == best) {
                        keys.insert(v.second.keyCols.begin(), v.second.keyCols.end());
                    }
                }
                const std::string field = "bs_rule_" + std::to_string(batchSkipCounter++);
                // fingerprint table of the full payload sets: for the edge-delta versions, if all of them
                // look up a plain B-tree relation by exactly the route, and the loop changes that relation
                // only by semi-naive merges (or not at all)
                std::string tableField;
                {
                    const ram::batchskip::Match* e = nullptr;
                    bool ok = true;
                    for (const auto& v : versions) {
                        if (sig(v.second) == best && !v.second.outerIsPayload) {
                            ok = ok && fpTableLookupOk(v.second);
                            e = &v.second;
                        }
                    }
                    const int ch = e != nullptr && ok ? loopChanges(loop, e->payloadRel) : 2;
                    if (ok && e != nullptr && ch != 2 && std::getenv("SOUFFLE_BATCH_SKIP_NO_FP_TABLE") == nullptr) {
                        FpTablePlan tp;
                        tp.field = "bs_fp_" + std::to_string(batchSkipCounter - 1);
                        tp.ruleField = field;
                        tp.label = ruleLabel(msg);
                        tp.deltaRel = ch == 1 ? synthesiser.getRelationName(synthesiser.lookup("@delta_" + e->payloadRel))
                                              : std::string();
                        tp.route = e->payloadRoute;
                        tp.payload = e->payloadCols;
                        synthesiser.currentClass->addField("souffle::batchskip::FpTable<" +
                                                                   std::to_string(tp.route.size()) + "," +
                                                                   std::to_string(tp.payload.size()) + ">",
                                tp.field, Visibility::Private);
                        tableField = tp.field;
                        if (rep) {
                            std::cerr << "batch-skip: rule " << field << " fingerprint table " << tp.field << " on "
                                      << e->payloadRel << (ch == 1 ? " (kept by its delta)" : " (not changed by the loop)")
                                      << "\n";
                        }
                        fpTablePlans.push_back(std::move(tp));
                    } else if (rep && e != nullptr) {
                        std::cerr << "batch-skip: rule " << field << " no fingerprint table ("
                                  << (!ok ? "lookup or representation" : "loop changes the payload relation otherwise")
                                  << ")\n";
                    }
                }
                std::size_t W = 0;
                for (auto& v : versions) {
                    if (sig(v.second) != best) {
                        continue;
                    }
                    BatchSkipPlan plan;
                    plan.field = field;
                    plan.m = v.second;
                    plan.m.keyCols.assign(keys.begin(), keys.end());
                    plan.routeArity = plan.m.payloadRoute.size();
                    if (!plan.m.outerIsPayload) {
                        plan.fpTable = tableField;
                    }
                    W = plan.m.payloadCols.size();
                    batchSkipPlans[v.first] = std::move(plan);
                }
                synthesiser.currentClass->addInclude("\"souffle/datastructure/BatchSkip.h\"");
                synthesiser.currentClass->addField("souffle::batchskip::Rule<" + std::to_string(keys.size()) + "," +
                                                           std::to_string(W) + ">",
                        field, Visibility::Private);
                fields.emplace_back(field, msg);
                if (rep) {
                    std::cerr << "batch-skip: rule " << field << " " << ruleLabel(msg) << ": " << bestN
                              << " version(s), key" << joinCols(std::vector<std::size_t>(keys.begin(), keys.end()))
                              << "\n";
                }
            }
            return fields;
        }

        std::string rangeExpr(const IndexOperation& iscan) {
            const auto* rel = synthesiser.lookup(iscan.getRelation());
            std::stringstream ss;
            auto bounds = getPaddedRangeBounds(*rel, iscan.getRangePattern().first, iscan.getRangePattern().second);
            ss << synthesiser.getRelationName(rel) << "->lowerUpperRange_" << isa->getSearchSignature(&iscan) << "("
               << bounds.first.str() << "," << bounds.second.str() << ",READ_OP_CONTEXT("
               << synthesiser.getOpContextName(*rel) << "))";
            return ss.str();
        }

        void emitConjunction(const std::vector<const Condition*>& conds, std::ostream& out) {
            for (std::size_t i = 0; i < conds.size(); i++) {
                out << (i ? " && " : "") << "(";
                dispatch(*conds[i], out);
                out << ")";
            }
        }

        std::string tupleOf(const std::string& env, const std::vector<std::size_t>& cols) {
            std::stringstream ss;
            ss << "{{";
            for (std::size_t i = 0; i < cols.size(); i++) {
                ss << (i ? "," : "") << env << "[" << cols[i] << "]";
            }
            ss << "}}";
            return ss.str();
        }

        /**
         * Top of a loop iteration: bring a fingerprint table up to date with the tuples that entered
         * its payload relation in the last iteration (the delta), or drop it while the rule does not skip.
         */
        void emitFpTableUpdate(const FpTablePlan& t, std::ostream& out) {
            const std::size_t W = t.payload.size();
            out << "if (!" << t.field << ".empty()) {\n";
            out << "if (!" << t.ruleField << ".active()) { " << t.field << ".clear(); }\n";
            out << "else {\n" << t.field << ".note();\n";
            if (!t.deltaRel.empty()) {
                out << "auto part = " << t.deltaRel << "->partition();\n";
                out << "PARALLEL_START_IF(souffle::parallelWorthIt(part))\n";
                out << R"cpp(
                   #if defined _OPENMP && _OPENMP < 200805
                           auto count = std::distance(part.begin(), part.end());
                           auto base = part.begin();
                           pfor(int index  = 0; index < count; index++) {
                               auto it = base + index;
                   #else
                           pfor(auto it = part.begin(); it < part.end(); it++) {
                   #endif
                   )cpp";
                out << "try{\n";
                out << "for(const auto& env0 : *it) {\n";
                out << t.field << ".add(std::array<RamDomain," << t.route.size() << ">" << tupleOf("env0", t.route)
                    << ", souffle::batchskip::rowFp<" << W << ">(std::array<RamDomain," << W << ">"
                    << tupleOf("env0", t.payload) << "));\n";
                out << "}\n";
                out << "} catch(std::exception &e) { signalHandler->error(e.what());}\n";
                out << "}\n";
                out << "PARALLEL_END\n";
            }
            out << "}\n}\n";
        }

        /** Fingerprint of a payload set: sum over the rows given by `rows` (a range-for header). */
        void emitFpSum(const std::string& acc, const std::string& loopHead, const std::string& rowEnv,
                const std::vector<std::size_t>& cols, std::ostream& out) {
            out << "souffle::batchskip::FpAcc " << acc << ";\n";
            out << loopHead << " { " << acc << ".add(souffle::batchskip::rowFp<" << cols.size()
                << ">(std::array<RamDomain," << cols.size() << ">" << tupleOf(rowEnv, cols) << ")); }\n";
        }

        /**
         * The body of the skipping form of an edge-delta query for one outer tuple env0: find the
         * route's payload set, claim (key, set), and run the inner loop only if the claim is new.
         * Uses a per-thread souffle::batchskip::Local named bsl.
         */
        void emitEdgeSkipTuple(const BatchSkipPlan& plan, std::ostream& out) {
            const auto& m = plan.m;
            const std::string& F = plan.field;
            const std::size_t K = m.keyCols.size();
            const std::size_t W = m.payloadCols.size();
            const std::size_t R = plan.routeArity;
            const std::string keyT = "std::array<RamDomain," + std::to_string(K) + ">";
                if (!m.betweenGates.empty()) {
                    out << "if(!(";
                    emitConjunction(m.betweenGates, out);
                    out << ")) continue;\n";
                }
                if (!m.innerGates.empty()) {
                    out << "{\nTuple<RamDomain," << m.payloadArity << "> env1{};\n";
                    for (std::size_t i = 0; i < m.payloadRoute.size(); i++) {
                        out << "env1[" << m.payloadRoute[i] << "] = env0[" << m.edgeRoute[i] << "];\n";
                    }
                    out << "if(!(";
                    emitConjunction(m.innerGates, out);
                    out << ")) continue;\n}\n";
                }
                out << "if (" << F << ".active()) {\n";
                out << "const std::array<RamDomain," << R << "> bsRoute" << tupleOf("env0", m.edgeRoute) << ";\n";
                out << "souffle::batchskip::SetRef bsRef;\nstd::size_t bsN;\n";
                // Payload relation with set layout, keyed exactly by the route: a frozen key's set id is an
                // exact identity of its payload set (frozen sets are deduplicated by content and their ids are
                // never reused while the relation lives), so use it instead of collecting and hashing the rows.
                // Young keys (no set id yet) take the fingerprint path below. The two kinds of ids are kept
                // apart by the tag in SetRef::b.
                const ram::Relation* bsPRel = synthesiser.lookup(m.payloadRel);
                bool bsSl = bsPRel->getRepresentation() == RelationRepresentation::SETLAYOUT;
                std::vector<std::size_t> bsSlKeyFrom;  // for each layout key column: the edge column bound to it
                if (bsSl) {
                    std::size_t bound = 0;
                    for (const auto* e : m.inner->getRangePattern().first) {
                        bound += isUndefValue(e) ? 0 : 1;
                    }
                    const auto& lk = bsPRel->getLayoutKeys();
                    bsSl = bound == m.payloadRoute.size() && lk.size() == m.payloadRoute.size();
                    for (std::size_t k = 0; bsSl && k < lk.size(); k++) {
                        auto it = std::find(m.payloadRoute.begin(), m.payloadRoute.end(), lk[k]);
                        if (it == m.payloadRoute.end()) {
                            bsSl = false;
                        } else {
                            bsSlKeyFrom.push_back(m.edgeRoute[static_cast<std::size_t>(it - m.payloadRoute.begin())]);
                        }
                    }
                }
                if (bsSl) {
                    out << "const RamDomain bsKv[] = {";
                    for (std::size_t k = 0; k < bsSlKeyFrom.size(); k++) {
                        out << (k ? "," : "") << "env0[" << bsSlKeyFrom[k] << "]";
                    }
                    out << "};\n";
                    out << "const uint32_t bsSid = " << synthesiser.getRelationName(bsPRel) << "->data.keySetId(bsKv);\n";
                    out << "auto bsC = bsl.cache.end();\n";
                    out << "if (bsSid != 0xFFFFFFFFu) { bsRef = souffle::batchskip::SetRef{bsSid, "
                           "souffle::batchskip::SET_LAYOUT_TAG}; bsN = "
                        << synthesiser.getRelationName(bsPRel) << "->data.setSize(bsSid); bsl.st.layoutIds++; }\n";
                    out << "else if (!" << F << ".audit() && (bsC = bsl.cache.find(bsRoute)) != bsl.cache.end()) { bsRef = bsC->second.ref; "
                           "bsN = bsC->second.n; bsl.st.cacheHits++; }\n";
                } else {
                    out << "auto bsC = " << F << ".audit() ? bsl.cache.end() : bsl.cache.find(bsRoute);\n";
                    out << "if (bsC != bsl.cache.end()) { bsRef = bsC->second.ref; bsN = bsC->second.n; "
                           "bsl.st.cacheHits++; }\n";
                }
                out << "else {\n";
                // set id time (profiling build): the whole id, gathering or scanning included
                out << "BS_PROF(const uint64_t bsI0 = souffle::batchskip::nowNs();)\n";
                out << "auto range = " << rangeExpr(*m.inner) << ";\n";
                out << "if (" << F << ".fpMode()) {\n";
                const std::string& T = plan.fpTable;
                if (!T.empty()) {
                    // full set from the fingerprint table; on a miss scan it once and make the entry
                    out << "if (" << T << ".get(bsRoute, bsRef, bsN)) {\nbsl.st.fpTable++;\n";
                    out << "if (" << F << ".audit()) {\n";
                    emitFpSum("bsK", "for(const auto& env1 : range)", "env1", m.payloadCols, out);
                    out << "if (!(souffle::batchskip::fpRef(bsK) == bsRef) || bsK.n != bsN) " << F
                        << ".auditTableBad(bsl);\n}\n";
                    out << "} else {\n";
                }
                emitFpSum("bsA", "for(const auto& env1 : range)", "env1", m.payloadCols, out);
                out << "bsN = bsA.n;\nif (bsN > 0) { bsRef = souffle::batchskip::fpRef(bsA); }\nbsl.st.fpScan++;\n";
                if (!T.empty()) {
                    out << T << ".put(bsRoute, bsA);\n}\n";
                }
                out << "} else {\n";
                out << "bsl.rows.clear();\n";
                out << "for(const auto& env1 : range) { bsl.rows.push_back(std::array<RamDomain," << W << ">"
                    << tupleOf("env1", m.payloadCols) << "); }\n";
                out << "bsN = bsl.rows.size();\n";
                out << "if (bsN > 0) { bsRef = " << F << ".intern(bsl.rows); }\n";
                out << "}\n";
                out << "BS_PROF(bsl.st.internNs += souffle::batchskip::nowNs() - bsI0;)\n";
                out << "bsl.cache.emplace(bsRoute, souffle::batchskip::Local<" << W << "," << R << ">::Cached{bsRef, bsN});\n";
                out << "}\n";
                out << "if (bsN == 0) continue;\n";
                out << "if (" << F << ".audit()) {\n";
                out << "auto range = " << rangeExpr(*m.inner) << ";\n";
                out << "bsl.rows.clear();\n";
                out << "for(const auto& env1 : range) { bsl.rows.push_back(std::array<RamDomain," << W << ">"
                    << tupleOf("env1", m.payloadCols) << "); }\n";
                out << F << ".auditSet(bsl, bsl.rows, souffle::batchskip::srcOf(bsRoute, 0));\n}\n";
                out << "BS_PROF(const uint64_t bsC0 = souffle::batchskip::nowNs();)\n";
                out << "const bool bsClaimed = " << F << ".claim(bsl, " << keyT << tupleOf("env0", m.keyCols)
                    << ", bsRef, bsN);\n";
                out << "BS_PROF(bsl.st.claimNs += souffle::batchskip::nowNs() - bsC0;)\n";
                out << "if (!bsClaimed) continue;\n";
                out << "}\n";
                out << "auto range = " << rangeExpr(*m.inner) << ";\n";
                out << "for(const auto& env1 : range) {\n";
                dispatch(m.inner->getOperation(), out);
                out << "}\n";
        }

        /** The skipping form of a query; the caller emits the plain form as the fallback. */
        void emitBatchSkipQuery(const Query& query, const BatchSkipPlan& plan, std::ostream& out) {
            const auto& m = plan.m;
            const std::string& F = plan.field;
            const std::size_t K = m.keyCols.size();
            const std::size_t W = m.payloadCols.size();
            const std::string outerName = synthesiser.getRelationName(synthesiser.lookup(
                    as<RelationOperation>(m.outer)->getRelation()));

            const Operation* next = &query.getOperation();
            std::vector<const Condition*> topConds;
            if (const auto* filter = as<Filter>(query.getOperation())) {
                next = &filter->getOperation();
                topConds.push_back(&filter->getCondition());
            }
            (void)next;

            std::stringstream preambleSS;
            for (const ram::Relation* rel : synthesiser.getReferencedRelations(query.getOperation())) {
                preambleSS << "CREATE_OP_CONTEXT(" << synthesiser.getOpContextName(*rel) << ","
                           << synthesiser.getRelationName(*rel) << "->createContext());\n";
                preambleSS << probeMemo(query, *rel);
            }
            preambleSS << headBatches(query);

            out << "[&](){\n";
            if (!topConds.empty()) {
                out << "{\n" << preambleSS.str() << "if(!(";
                dispatch(*topConds[0], out);
                out << ")) return;\n}\n";
            }

            const std::string keyT = "std::array<RamDomain," + std::to_string(K) + ">";
            if (!m.outerIsPayload) {
                // t0 = edge (delta), t1 = payload (index range per route)
                const std::size_t R = plan.routeArity;
                out << "auto part = " << outerName << "->partition();\n";
                out << "BS_PROF(const uint64_t bsR0 = souffle::batchskip::nowNs();)\n";
                out << "PARALLEL_START_IF(souffle::parallelWorthIt(part))\n";
                out << preambleSS.str();
                out << "souffle::batchskip::Local<" << W << "," << R << "> bsl;\n";
                out << "BS_PROF(const uint64_t bsB0 = souffle::batchskip::nowNs();)\n";
                out << R"cpp(
                   #if defined _OPENMP && _OPENMP < 200805
                           auto count = std::distance(part.begin(), part.end());
                           auto base = part.begin();
                           pfor_nowait(int index  = 0; index < count; index++) {
                               auto it = base + index;
                   #else
                           pfor_nowait(auto it = part.begin(); it < part.end(); it++) {
                   #endif
                   )cpp";
                out << "try{\n";
                out << "for(const auto& env0 : *it) {\n";
                emitEdgeSkipTuple(plan, out);
                out << "}\n";
                out << "} catch(std::exception &e) { signalHandler->error(e.what());}\n";
                out << "}\n";
                out << "BS_PROF(bsl.st.busyNs = souffle::batchskip::nowNs() - bsB0;)\n";
                out << F << ".merge(bsl);\n";
                out << "PARALLEL_END\n";
                out << "BS_PROF(" << F << ".profRegion(souffle::batchskip::nowNs() - bsR0, 0);)\n";
            } else {
                // t0 = payload (delta), grouped by route; t1 = edge (index range per route).
                // Phase 1 (parallel over the delta's chunks): scatter tuples into per-thread buckets by a
                // hash of the route. Phase 2 (parallel over buckets): gather a bucket, sort it by route and
                // payload, and process its route groups. A route group never spans two buckets.
                const std::size_t AP = m.payloadArity;
                const std::string rowT = "Tuple<RamDomain," + std::to_string(AP) + ">";
                std::vector<std::size_t> allCols;
                for (std::size_t c = 0; c < AP; c++) {
                    allCols.push_back(c);
                }
                std::stringstream routeCols;
                routeCols << "std::array<std::size_t," << m.payloadRoute.size() << ">{{";
                for (std::size_t i = 0; i < m.payloadRoute.size(); i++) {
                    routeCols << (i ? "," : "") << m.payloadRoute[i];
                }
                routeCols << "}}";
                // Phase 1 (parallel over the delta's chunks): scatter tuples into per-thread buckets by a hash
                // of the route. Phase 2 (parallel over buckets): gather, sort by route and payload, split into
                // route groups and count each group's edges. Phase 3: cut groups into work items of about equal
                // weight (rows x edges). Phase 4 (parallel over work items): claim and run.
                out << "auto part = " << outerName << "->partition();\n";
                out << "const std::size_t bsNT = static_cast<std::size_t>(souffle::batchskip::maxThreads());\n";
                out << "const std::size_t bsNB = souffle::batchskip::bucketsFor(" << relSizeExpr(outerName)
                    << ", bsNT);\n";
                out << "std::vector<std::vector<" << rowT << ">> bsBk(bsNT * bsNB);\n";
                out << "souffle::batchskip::RowBuf<" << rowT << "> bsAll;\n";
                out << "std::vector<std::size_t> bsOff(bsNB + 1, 0);\n";
                out << "std::vector<std::vector<souffle::batchskip::GroupTask>> bsGT(bsNT);\n";
                out << "std::vector<souffle::batchskip::SliceTask> bsTasks;\n";
                out << "souffle::batchskip::ClaimDecisions bsDec;\n";
                out << "BS_PROF(const uint64_t bsR0 = souffle::batchskip::nowNs();)\n";
                out << "PARALLEL_START_IF(bsNB > 1 && souffle::parallelWorthIt(part))\n";
                out << preambleSS.str();
                out << "souffle::batchskip::Local<" << W << ",1> bsl;\n";
                out << "BS_PROF(const uint64_t bsB0 = souffle::batchskip::nowNs();)\n";
                out << "const std::size_t bsTid = static_cast<std::size_t>(souffle::batchskip::threadIndex());\n";
                out << R"cpp(
                   #if defined _OPENMP && _OPENMP < 200805
                           auto count = std::distance(part.begin(), part.end());
                           auto base = part.begin();
                           pfor(int index  = 0; index < count; index++) {
                               auto it = base + index;
                   #else
                           pfor(auto it = part.begin(); it < part.end(); it++) {
                   #endif
                   )cpp";
                out << "for(const auto& t : *it) {\n";
                out << "const " << rowT << " bsT" << tupleOf("t", allCols) << ";\n";
                out << "bsBk[bsTid * bsNB + souffle::batchskip::hashAt(bsT, " << routeCols.str()
                    << ") % bsNB].push_back(bsT);\n";
                out << "}\n}\n";
                out << "\n#ifdef _OPENMP\n#pragma omp single\n#endif\n{\n";
                out << "for (std::size_t b = 0; b < bsNB; b++) { std::size_t n = 0; for (std::size_t t = 0; t < bsNT; "
                       "t++) n += bsBk[t * bsNB + b].size(); bsOff[b + 1] = bsOff[b] + n; }\n";
                out << "bsAll.resize(bsOff[bsNB]);\n}\n";
                out << "pfor(std::size_t bsb = 0; bsb < bsNB; bsb++) {\n";
                out << "try{\n";
                out << "std::size_t bsP = bsOff[bsb];\n";
                out << "for (std::size_t bst = 0; bst < bsNT; bst++) { auto& v = bsBk[bst * bsNB + bsb]; "
                       "std::copy(v.begin(), v.end(), bsAll.begin() + static_cast<std::ptrdiff_t>(bsP)); "
                       "bsP += v.size(); std::vector<" << rowT << ">().swap(v); }\n";
                out << "std::sort(bsAll.begin() + static_cast<std::ptrdiff_t>(bsOff[bsb]), bsAll.begin() + "
                       "static_cast<std::ptrdiff_t>(bsOff[bsb + 1]), [](const "
                    << rowT << "& a, const " << rowT << "& b) {\n";
                for (auto c : m.payloadRoute) {
                    out << "if (a[" << c << "] != b[" << c << "]) return a[" << c << "] < b[" << c << "];\n";
                }
                for (auto c : m.payloadCols) {
                    out << "if (a[" << c << "] != b[" << c << "]) return a[" << c << "] < b[" << c << "];\n";
                }
                out << "return false; });\n";
                out << "for (std::size_t bsB = bsOff[bsb], bsE = 0; bsB < bsOff[bsb + 1]; bsB = bsE) {\n";
                out << "bsE = bsB + 1;\n";
                out << "while (bsE < bsOff[bsb + 1]";
                for (auto c : m.payloadRoute) {
                    out << " && bsAll[bsE][" << c << "] == bsAll[bsB][" << c << "]";
                }
                out << ") bsE++;\n";
                out << "const auto& env0 = bsAll[bsB];\n";
                if (!m.betweenGates.empty()) {
                    out << "if(!(";
                    emitConjunction(m.betweenGates, out);
                    out << ")) continue;\n";
                }
                out << "auto range = " << rangeExpr(*m.inner) << ";\n";
                out << "std::size_t bsNE = 0;\nfor (auto bsIt = range.begin(); bsIt != range.end(); ++bsIt) bsNE++;\n";
                out << "if (bsNE > 0) bsGT[bsTid].push_back(souffle::batchskip::GroupTask{bsB, bsE, bsNE});\n";
                out << "}\n";
                out << "} catch(std::exception &e) { signalHandler->error(e.what());}\n";
                out << "}\n";
                out << "\n#ifdef _OPENMP\n#pragma omp single\n#endif\n{\n";
                out << "souffle::batchskip::planSlices(bsGT, bsTasks, bsNT, &bsDec);\n}\n";
                out << "BS_PROF(if (bsTid == 0) { " << F << ".prof.prepNs += souffle::batchskip::nowNs() - bsR0; })\n";
                out << "pfor_nowait(std::size_t bsk = 0; bsk < bsTasks.size(); bsk++) {\n";
                out << "try{\n";
                out << "const auto& bsTask = bsTasks[bsk];\n";
                out << "const std::size_t bsB = bsTask.b, bsE = bsTask.e, bsN = bsE - bsB;\n";
                out << "const auto& env0 = bsAll[bsB];\n";
                out << "bool bsHave = false;\nsouffle::batchskip::SetRef bsRef;\n";
                out << "std::size_t bsOrd = 0;\n";
                out << "auto range = " << rangeExpr(*m.inner) << ";\n";
                out << "for(const auto& env1 : range) {\n";
                out << "const std::size_t bsO = bsOrd++;\n";
                out << "if (bsO < bsTask.lo) continue;\n";
                out << "if (bsO >= bsTask.hi) break;\n";
                if (!m.innerGates.empty()) {
                    out << "if(!(";
                    emitConjunction(m.innerGates, out);
                    out << ")) continue;\n";
                }
                // a row piece of a split group (role 2) waits for the claim of its leader (role 1)
                out << "if (bsTask.role == 2) {\n";
                out << "if (!souffle::batchskip::awaitClaim(bsDec, bsTask)) continue;\n";
                out << "} else if (" << F << ".active()) {\n";
                out << "if (!bsHave) {\n";
                out << "BS_PROF(const uint64_t bsI0 = souffle::batchskip::nowNs();)\n";
                out << "if (" << F << ".fpMode()) {\n";
                emitFpSum("bsA", "for (std::size_t bsi = bsB; bsi < bsE; bsi++)", "bsAll[bsi]", m.payloadCols, out);
                out << "bsRef = souffle::batchskip::fpRef(bsA);\nbsl.st.fpGroup++;\n";
                out << "if (" << F << ".audit()) {\nbsl.rows.clear();\n";
                out << "for (std::size_t bsi = bsB; bsi < bsE; bsi++) { bsl.rows.push_back(std::array<RamDomain,"
                    << W << ">" << tupleOf("bsAll[bsi]", m.payloadCols) << "); }\n";
                out << F << ".auditSet(bsl, bsl.rows, souffle::batchskip::srcOf(std::array<RamDomain,"
                    << m.payloadRoute.size() << ">" << tupleOf("env0", m.payloadRoute) << ", 1 + " << F
                    << ".queryNo()));\n}\n";
                out << "} else {\nbsl.rows.clear();\n";
                out << "for (std::size_t bsi = bsB; bsi < bsE; bsi++) { bsl.rows.push_back(std::array<RamDomain,"
                    << W << ">" << tupleOf("bsAll[bsi]", m.payloadCols) << "); }\n";
                out << "bsRef = " << F << ".intern(bsl.rows);\n}\n";
                out << "bsHave = true;\n";
                out << "BS_PROF(bsl.st.internNs += souffle::batchskip::nowNs() - bsI0;)\n}\n";
                out << "BS_PROF(const uint64_t bsC0 = souffle::batchskip::nowNs();)\n";
                out << "const bool bsClaimed = " << F << ".claim(bsl, " << keyT << tupleOf("env1", m.keyCols)
                    << ", bsRef, bsN);\n";
                out << "souffle::batchskip::postClaim(bsDec, bsTask, bsClaimed);\n";
                out << "BS_PROF(bsl.st.claimNs += souffle::batchskip::nowNs() - bsC0;)\n";
                out << "if (!bsClaimed) continue;\n";
                out << "} else {\nsouffle::batchskip::postClaim(bsDec, bsTask, true);\n}\n";
                out << "for (std::size_t bsi = bsTask.rb; bsi < bsTask.re; bsi++) {\n";
                out << "const auto& env0 = bsAll[bsi];\n";
                if (!m.betweenElement.empty()) {
                    out << "if(";
                    emitConjunction(m.betweenElement, out);
                    out << ") {\n";
                }
                dispatch(m.inner->getOperation(), out);
                if (!m.betweenElement.empty()) {
                    out << "}\n";
                }
                out << "}\n";  // element loop
                out << "}\n";  // edge loop
                out << "} catch(std::exception &e) { signalHandler->error(e.what());}\n";
                out << "}\n";  // pfor over work items
                out << "BS_PROF(bsl.st.busyNs = souffle::batchskip::nowNs() - bsB0;)\n";
                out << F << ".merge(bsl);\n";
                out << "PARALLEL_END\n";
                out << "BS_PROF(" << F << ".profRegion(souffle::batchskip::nowNs() - bsR0, 1);)\n";
            }
            out << "}\n();\n";
        }

    public:
        CodeEmitter(Synthesiser& syn) : synthesiser(syn), glb(synthesiser.glb) {
            rec = [&](auto& out, const auto* value) {
                out << "ramBitCast(";
                dispatch(*value, out);
                out << ")";
            };
            recWithDefault = [&](auto& out, const auto* value) {
                if (!isUndefValue(&*value)) {
                    rec(out, value);
                } else {
                    out << "0";
                }
            };
        }

        std::pair<std::stringstream, std::stringstream> getPaddedRangeBounds(const ram::Relation& rel,
                const std::vector<Expression*>& rangePatternLower,
                const std::vector<Expression*>& rangePatternUpper) {
            std::stringstream low;
            std::stringstream high;

            // making this distinction for provenance
            std::size_t realArity = rel.getArity();
            std::size_t arity = rangePatternLower.size();

            low << "Tuple<RamDomain," << realArity << ">{{";
            high << "Tuple<RamDomain," << realArity << ">{{";

            for (std::size_t column = 0; column < arity; column++) {
                std::string supremum;
                std::string infimum;

                switch (rel.getAttributeTypes()[column][0]) {
                    case 'f':
                        supremum = "ramBitCast<RamDomain>(MIN_RAM_FLOAT)";
                        infimum = "ramBitCast<RamDomain>(MAX_RAM_FLOAT)";
                        break;
                    case 'u':
                        supremum = "ramBitCast<RamDomain>(MIN_RAM_UNSIGNED)";
                        infimum = "ramBitCast<RamDomain>(MAX_RAM_UNSIGNED)";
                        break;
                    default:
                        supremum = "ramBitCast<RamDomain>(MIN_RAM_SIGNED)";
                        infimum = "ramBitCast<RamDomain>(MAX_RAM_SIGNED)";
                }

                // if we have an inequality where either side is not set
                if (column != 0) {
                    low << ", ";
                    high << ", ";
                }

                if (isUndefValue(rangePatternLower[column])) {
                    low << supremum;
                } else {
                    low << "ramBitCast(";
                    dispatch(*rangePatternLower[column], low);
                    low << ")";
                }

                if (isUndefValue(rangePatternUpper[column])) {
                    high << infimum;
                } else {
                    high << "ramBitCast(";
                    dispatch(*rangePatternUpper[column], high);
                    high << ")";
                }
            }

            low << "}}";
            high << "}}";
            return std::make_pair(std::move(low), std::move(high));
        }

        // -- relation statements --

        void visit_(type_identity<IO>, const IO& io, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);

            synthesiser.currentClass->addInclude("\"souffle/io/IOSystem.h\"", true);

            // print directives as C++ initializers
            auto printDirectives = [&](const std::map<std::string, std::string>& registry) {
                auto cur = registry.begin();
                if (cur == registry.end()) {
                    return;
                }
                out << "{{" << raw_str(cur->first) << "," << raw_str(cur->second) << "}";
                ++cur;
                for (; cur != registry.end(); ++cur) {
                    out << ",{" << raw_str(cur->first) << "," << raw_str(cur->second) << "}";
                }
                out << '}';
            };

            const auto& directives = io.getDirectives();
            const std::string& op = io.get("operation");
            out << "if (performIO) {\n";

            // get some table details
            const std::string relName = synthesiser.getRelationName(synthesiser.lookup(io.getRelation()));
            if (op == "input") {
                const std::size_t loadId = synthesiser.loadIds.at(&io);
                out << "if (asyncIO.isPrefetched(" << loadId << ")) {\n";
                out << "asyncIO.finishLoad(" << loadId << ");\n";
                out << "} else {\n";
                out << "asyncIO.waitRelation(&*" << relName << ");\n";
                out << "try {";
                out << "std::map<std::string, std::string> directiveMap(";
                printDirectives(directives);
                out << ");\n";
                out << R"_(if (!inputDirectory.empty()) {)_";
                out << R"_(directiveMap["fact-dir"] = inputDirectory;)_";
                out << "}\n";
                out << "asyncIO.runSync(true, [&]() {\n";
                if (!glb.config().has("no-live")) {
                    out << liveIoScope("load", io.getRelation(), "&*" + relName,
                            liveSizeCheap(*synthesiser.lookup(io.getRelation())));
                }
                out << "IOSystem::getInstance().getReader(";
                out << "directiveMap, symTable, recordTable";
                out << ")->readAll(*" << relName;
                out << ");\n";
                out << "});\n";
                out << "} catch (std::exception& e) {asyncIO.exitWithError(std::string(\"Error loading "
                    << io.getRelation() << " data: \") + e.what() + \"\\n\");}\n";
                out << "}\n";
            } else if (op == "output" || op == "printsize") {
                const auto streamed = synthesiser.streamIds.find(&io);
                if (streamed != synthesiser.streamIds.end()) {
                    out << "if (!asyncIO.streamFinish(" << streamed->second << ", &*" << relName << ")) {\n";
                }
                out << "try {";
                out << "std::map<std::string, std::string> directiveMap(";
                printDirectives(directives);
                out << ");\n";
                out << R"_(if (outputDirectory == "-"){)_";
                out << R"_(directiveMap["IO"] = "stdout"; directiveMap["headers"] = "true";)_";
                out << "}\n";
                out << R"_(else if (!outputDirectory.empty()) {)_";
                out << R"_(directiveMap["output-dir"] = outputDirectory;)_";
                out << "}\n";
                out << "if (asyncIO.enabled() && AsyncIO::deferrable(directiveMap)) {\n";
                out << "auto* relPtr = &*" << relName << ";\n";
                out << "asyncIO.submitStore(relPtr, directiveMap, [this, relPtr, directiveMap]() {\n";
                if (!glb.config().has("no-live")) {
                    out << liveIoScope("store", io.getRelation(), "relPtr",
                            liveSizeCheap(*synthesiser.lookup(io.getRelation())));
                }
                out << "IOSystem::getInstance().getWriter(directiveMap, symTable, recordTable)"
                       "->writeAll(*relPtr);\n";
                out << "});\n";
                out << "} else {\n";
                out << "asyncIO.checkErrors();\n";
                out << "asyncIO.runSync(false, [&]() {\n";
                if (!glb.config().has("no-live")) {
                    out << liveIoScope("store", io.getRelation(), "&*" + relName,
                            liveSizeCheap(*synthesiser.lookup(io.getRelation())));
                }
                out << "IOSystem::getInstance().getWriter(";
                out << "directiveMap, symTable, recordTable";
                out << ")->writeAll(*" << relName << ");\n";
                out << "});\n";
                out << "}\n";
                out << "} catch (std::exception& e) {asyncIO.exitWithError(e.what());}\n";
                if (streamed != synthesiser.streamIds.end()) {
                    out << "}\n";
                }
            } else {
                assert("Wrong i/o operation");
            }
            out << "}\n";
            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<Query>, const Query& query, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            planSinkCode = planSinkFor(query);

            // copy of a whole relation into a set-layout relation: merge and close the round
            if (auto merge = matchSetLayoutMerge(query)) {
                out << merge->first << "->mergeFrom(*" << merge->second << ");\n";
                PRINT_END_COMMENT(out);
                return;
            }

            // copy of a whole relation (e.g. new into full): partitioned bulk merge
            if (auto merge = matchMerge(query)) {
                synthesiser.currentClass->addInclude("\"souffle/datastructure/BulkInsert.h\"");
                out << "souffle::bulk::merge(*" << merge->first << ", *" << merge->second << ");\n";
                PRINT_END_COMMENT(out);
                return;
            }

            // batch skip: skipping form while the rule's state is active, plain form otherwise
            if (auto bs = batchSkipPlans.find(&query); bs != batchSkipPlans.end()) {
                const auto& bsF = bs->second.field;
                out << "{\n";
                out << "BS_PROF(const uint64_t bsQ0 = souffle::batchskip::nowNs();)\n";
                const std::string bsOuter = synthesiser.getRelationName(
                        synthesiser.lookup(as<RelationOperation>(bs->second.m.outer)->getRelation()));
                out << "const bool bsQS = " << bsF << ".useSkip(" << (bs->second.m.outerIsPayload ? "true" : "false")
                    << ", " << relSizeExpr(bsOuter) << ");\n";
                out << "if (bsQS) {\n";
                // the skipping form runs its own parallel regions (no SplittingLoop): plan choice
                // takes its wall time, counted for the whole team
                if (!planSinkCode.empty()) {
                    out << "const auto apT0 = std::chrono::steady_clock::now();\n";
                }
                emitBatchSkipQuery(query, bs->second, out);
                if (!planSinkCode.empty()) {
                    out << "{ const auto apT = static_cast<std::uint64_t>(std::chrono::duration_cast<"
                           "std::chrono::nanoseconds>(std::chrono::steady_clock::now() - apT0).count()); "
                        << planSinkCode << "->add(apT, 1, apT); }\n";
                }
                out << "} else {\n";
                emitPlainQuery(query, out);
                out << "}\n";
                out << "BS_PROF(" << bsF << ".profQuery(bsQS, souffle::batchskip::nowNs() - bsQ0);)\n";
                out << planBatchSkipGuard(query) << bsF << ".endQuery();\n";
                out << "}\n";
                PRINT_END_COMMENT(out);
                return;
            }
            if (auto qb = planQueryBuffer(query)) {
                const auto& [name, buf, arity] = *qb;
                synthesiser.currentClass->addInclude("\"souffle/datastructure/BulkInsert.h\"");
                // a query of a RuleGroup: the group declares the buffer and flushes it after its
                // parallel region (see emitRuleGroup)
                const auto hoisted = groupQueryBuffers.find(&query);
                const std::string bufName = hoisted != groupQueryBuffers.end() ? hoisted->second : buf;
                visit(query, [&](const Insert& ins) { bufferedInserts[&ins] = bufName; });
                if (hoisted != groupQueryBuffers.end()) {
                    emitPlainQuery(query, out);
                } else {
                    out << "{\nsouffle::bulk::InsertBuffer<Tuple<RamDomain," << arity << ">> " << buf << ";\n";
                    emitPlainQuery(query, out);
                    out << "souffle::bulk::flush(*" << synthesiser.getRelationName(synthesiser.lookup(name)) << ", "
                        << buf << ");\n}\n";
                }
                visit(query, [&](const Insert& ins) { bufferedInserts.erase(&ins); });
                PRINT_END_COMMENT(out);
                return;
            }
            emitPlainQuery(query, out);
            PRINT_END_COMMENT(out);
        }

        void emitPlainQuery(const Query& query, std::ostream& out) {

            // split terms of conditions of outer filter operation
            // into terms that require a context and terms that
            // do not require a context
            const Operation* next = &query.getOperation();
            VecOwn<Condition> requireCtx;
            VecOwn<Condition> freeOfCtx;
            if (const auto* filter = as<Filter>(query.getOperation())) {
                next = &filter->getOperation();
                // Check terms of outer filter operation whether they can be pushed before
                // the context-generation for speed imrovements
                auto conditions = toConjunctionList(&filter->getCondition());
                for (auto const& cur : conditions) {
                    bool needContext = false;
                    visit(*cur, [&](const ExistenceCheck&) { needContext = true; });
                    visit(*cur, [&](const ProvenanceExistenceCheck&) { needContext = true; });
                    if (needContext) {
                        requireCtx.push_back(clone(cur));
                    } else {
                        freeOfCtx.push_back(clone(cur));
                    }
                }
                // discharge conditions that do not require a context
                if (freeOfCtx.size() > 0) {
                    out << "if(";
                    dispatch(*toCondition(freeOfCtx), out);
                    out << ") {\n";
                }
            }

            // outline each search operation to improve compilation time
            out << "[&]()";
            // enclose operation in its own scope
            out << "{\n";

            // check whether loop nest can be parallelized
            bool isParallel = visitExists(
                    *next, [&](const Node& n) { return as<AbstractParallel, AllowCrossCast>(n); });

            // reset preamble
            preamble.str("");
            preamble.clear();
            preambleIssued = false;

            // create operation contexts for this operation
            for (const ram::Relation* rel : synthesiser.getReferencedRelations(query.getOperation())) {
                preamble << "CREATE_OP_CONTEXT(" << synthesiser.getOpContextName(*rel);
                preamble << "," << synthesiser.getRelationName(*rel);
                preamble << "->createContext());\n";
                preamble << probeMemo(query, *rel);
            }
            preamble << headBatches(query);

            // discharge conditions that require a context
            if (isParallel) {
                if (requireCtx.size() > 0) {
                    preamble << "if(";
                    dispatch(*toCondition(requireCtx), preamble);
                    preamble << ") {\n";
                    dispatch(*next, out);
                    out << "}\n";
                } else {
                    dispatch(*next, out);
                }
            } else {
                out << preamble.str();
                if (requireCtx.size() > 0) {
                    out << "if(";
                    dispatch(*toCondition(requireCtx), out);
                    out << ") {\n";
                    dispatch(*next, out);
                    out << "}\n";
                } else {
                    dispatch(*next, out);
                }
            }

            if (isParallel) {
                out << "PARALLEL_END\n";  // end parallel
            }

            out << "}\n";
            out << "();";  // call lambda

            if (freeOfCtx.size() > 0) {
                out << "}\n";
            }
        }

        void visit_(type_identity<Clear>, const Clear& clear, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);

            auto Relation = synthesiser.lookup(clear.getRelation());
            bool isIntermediate =
                    !contains(synthesiser.storeRelations, Relation->getName()) && !Relation->isTemp();

            if (isIntermediate) {
                // exit purge: only frees memory right before the process ends
                out << (contains(synthesiser.exitClears, &clear) ? "if (pruneImdtRels && !souffle::exitAfterRun()) "
                                                                 : "if (pruneImdtRels) ");
            }
            if (Relation->isTemp() && !isIntermediate && Relation->getName().rfind("@new_", 0) == 0) {
                // refilled by the next round: keep the nodes for its next bulk load
                out << "souffle::bulk::purgeKeepNodes(*" << synthesiser.getRelationName(Relation) << ");\n";
            } else if (Relation->isTemp() || isIntermediate) {
                out << synthesiser.getRelationName(Relation) << "->purge();\n";
            }

            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<LogSize>, const LogSize& size, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            out << "ProfileEventSingleton::instance().makeQuantityEvent(";
            out << raw_str(size.getMessage()) << ",";
            out << relSizeExpr(synthesiser.getRelationName(synthesiser.lookup(size.getRelation()))) << ",iter);";
            PRINT_END_COMMENT(out);
        }

        // -- control flow statements --

        void visit_(type_identity<Sequence>, const Sequence& seq, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            // nested sequences that hold only rules are spliced in, so rules of one round that
            // the translator put into separate sequences can form one group
            std::vector<Statement*> stmts;
            for (auto* cur : seq.getStatements()) {
                spliceRuleSequences(cur, stmts);
            }
            std::size_t i = 0;
            while (i < stmts.size()) {
                // a run of rules that can share one parallel region (stage 1 of the scheduler)
                if (auto first = ruleTask(*stmts[i])) {
                    std::vector<RuleTask> run{*first};
                    std::size_t j = i + 1;
                    for (; j < stmts.size(); j++) {
                        auto t = ruleTask(*stmts[j]);
                        if (!t) {
                            break;
                        }
                        run.push_back(*t);
                    }
                    emitRuleRun(run, out);
                    i = j;
                    continue;
                }
                noteRuleBarrier(*stmts[i]);
                std::size_t j = i;
                while (j < stmts.size() && bulkFeatureOn("bulk-groups") && mergeSwapOrClear(*stmts[j])) {
                    j++;
                }
                if (j - i >= 2) {
                    std::vector<const Node*> runStmts(stmts.begin() + i, stmts.begin() + j);
                    emitPart(runStmts, [&](std::ostream& o) { emitMergeRun(stmts, i, j, o); }, out);
                    i = j;
                } else if (isQueryStatement(*stmts[i]) || isA<IO>(stmts[i])) {
                    emitPart({stmts[i]}, [&](std::ostream& o) { dispatch(*stmts[i], o); }, out);
                    i++;
                } else {
                    dispatch(*stmts[i], out);
                    i++;
                }
            }
            PRINT_END_COMMENT(out);
        }

        /** A query, possibly in a DebugInfo (a self-contained statement that split output may outline,
         * like an IO statement or a run of merges) */
        static bool isQueryStatement(const Statement& stmt) {
            const auto* dbg = as<DebugInfo>(stmt);
            return isA<Query>(dbg != nullptr ? &dbg->getStatement() : &stmt);
        }

        /** Appends stmt to out, or its statements if it is a sequence of rule tasks only. */
        void spliceRuleSequences(Statement* stmt, std::vector<Statement*>& out) {
            const auto* seq = as<Sequence>(stmt);
            if (seq != nullptr && bulkFeatureOn("bulk-groups") && onlyMergeRun(*seq)) {
                // the merge, swap and clear of one relation (end of a loop iteration, end of a
                // stratum) sit in a sequence of their own; spliced in, the merges of all
                // relations can form one bulk group
                for (auto* cur : seq->getStatements()) {
                    spliceRuleSequences(cur, out);
                }
                return;
            }
            if (seq == nullptr || !bulkFeatureOn("concurrent-rules") || !onlyRuleTasks(*seq)) {
                out.push_back(stmt);
                return;
            }
            for (auto* cur : seq->getStatements()) {
                spliceRuleSequences(cur, out);
            }
        }

        /** True if seq (and every nested sequence) holds only merges, swaps and clears. */
        bool onlyMergeRun(const Sequence& seq) const {
            if (seq.getStatements().empty()) {
                return false;
            }
            for (const auto* cur : seq.getStatements()) {
                if (const auto* inner = as<Sequence>(cur)) {
                    if (!onlyMergeRun(*inner)) {
                        return false;
                    }
                } else if (!mergeSwapOrClear(*cur)) {
                    return false;
                }
            }
            return true;
        }

        bool onlyRuleTasks(const Sequence& seq) {
            for (const auto* cur : seq.getStatements()) {
                if (const auto* inner = as<Sequence>(cur)) {
                    if (!onlyRuleTasks(*inner)) {
                        return false;
                    }
                } else if (!ruleTask(*cur)) {
                    return false;
                }
            }
            return true;
        }

        /** A rule (query) that may run concurrently with its neighbours in a RuleGroup. */
        struct RuleTask {
            const Statement* stmt;  // the statement as it stands in the sequence
            const DebugInfo* dbg;   // its DebugInfo wrapper, if any
            const Query* query;
            bool loop;   // outer operation is a splittable parallel scan
            bool alone;  // keeps its own parallel region, but later rules may move ahead of it
            const BatchSkipPlan* bs = nullptr;  // a batch-skip query that runs as a loop of the group
            std::set<std::string> reads, writes;
        };

        /**
         * Counts for SOUFFLE_SCHED_REPORT (set when compiling): rule groups, and why statements keep
         * their barrier. Printed to stderr when the compiler exits.
         */
        struct SchedReport {
            std::map<std::string, std::size_t> counts;
            ~SchedReport() {
                if (std::getenv("SOUFFLE_SCHED_REPORT") != nullptr) {
                    for (const auto& [what, n] : counts) {
                        std::cerr << "concurrent rules: " << what << ": " << n << "\n";
                    }
                }
            }
        };

        static void schedNote(const std::string& what, std::size_t n = 1) {
            static SchedReport report;
            report.counts[what] += n;
        }

        /** Records why a statement is not a rule task (SOUFFLE_SCHED_REPORT only). */
        void noteRuleBarrier(const Statement& stmt) {
            if (std::getenv("SOUFFLE_SCHED_REPORT") == nullptr) {
                return;
            }
            std::string why;
            ruleTask(stmt, &why);
            schedNote("not a rule task: " + why);
        }

        /**
         * The rule task of a statement, or nullopt (with the reason in *why) if the statement keeps
         * its own barrier and nothing moves across it. A rule task is a query, possibly in a
         * DebugInfo, that only inserts (plain Insert: no erase, no guarded insert, no
         * auto-increment), and is not a merge. It joins a group if its outer operation is a
         * splittable ParallelScan / ParallelIndexScan right below the outer filter, or if it has no
         * parallel operation at all. Otherwise (batch-skip queries, other parallel operations,
         * scans with a break) it runs alone, but rules that do not conflict with it may move ahead
         * of it into a group.
         */
        std::optional<RuleTask> ruleTask(const Statement& stmt, std::string* why = nullptr) {
            auto no = [&](const char* reason) -> std::optional<RuleTask> {
                if (why != nullptr) {
                    *why = reason;
                }
                return std::nullopt;
            };
            if (!bulkFeatureOn("concurrent-rules")) {
                return no("feature off");
            }
            const auto* dbg = as<DebugInfo>(stmt);
            const auto* query = as<Query>(dbg != nullptr ? &dbg->getStatement() : &stmt);
            if (query == nullptr) {
                return no(dbg != nullptr ? "debug-wrapped non-query" : nodeKindName(stmt));
            }
            if (matchSetLayoutMerge(*query) || matchMerge(*query)) {
                return no("merge");
            }
            const char* reason = nullptr;
            visit(*query, [&](const Node& n) {
                if (isA<Erase>(n)) {
                    reason = "erase";
                } else if (const auto* gi = as<GuardedInsert>(n); gi != nullptr && !gi->isClaim()) {
                    reason = "guarded insert";
                } else if (isA<AutoIncrement>(n)) {
                    reason = "auto-increment";
                }
            });
            if (reason != nullptr) {
                return no(reason);
            }
            const Operation* next = &query->getOperation();
            if (const auto* filter = as<Filter>(next)) {
                next = &filter->getOperation();
            }
            std::size_t nPar = 0;
            visit(*query, [&](const Node& n) {
                if (as<AbstractParallel, AllowCrossCast>(n) != nullptr) {
                    nPar++;
                }
            });
            bool loop = false;
            const char* alone = nullptr;
            const BatchSkipPlan* bs = nullptr;
            if (auto it = batchSkipPlans.find(query); it != batchSkipPlans.end()) {
                // its plain form is an ordinary scan; the skipping form joins the group too if its
                // outer loop is that scan (edge delta), and otherwise runs alone before the group
                if (bulkFeatureOn("batch-skip-groups") && nPar == 1 &&
                        (isA<ParallelScan>(next) || isA<ParallelIndexScan>(next)) &&
                        splittable(*as<TupleOperation>(next))) {
                    bs = &it->second;
                    loop = true;
                } else {
                    alone = "batch-skip query";
                }
            } else if (nPar > 0) {
                if (nPar != 1 || !(isA<ParallelScan>(next) || isA<ParallelIndexScan>(next))) {
                    alone = "parallel operation other than a scan";
                } else if (!splittable(*as<TupleOperation>(next))) {
                    alone = "parallel scan with a break";
                } else {
                    loop = true;
                }
            }
            if (alone != nullptr && why != nullptr) {
                *why = alone;
            }
            RuleTask t{&stmt, dbg, query, loop, alone != nullptr, bs, {}, {}};
            bool nested = false;
            collectRelationUses(*query, t.reads, t.writes, nested);
            if (nested) {
                return no("nested control flow");
            }
            return t;
        }

        static const char* nodeKindName(const Statement& stmt) {
            if (isA<Exit>(stmt)) return "exit";
            if (isA<Swap>(stmt)) return "swap";
            if (isA<Clear>(stmt)) return "clear";
            if (isA<IO>(stmt)) return "io";
            if (isA<Loop>(stmt)) return "loop";
            if (isA<Call>(stmt)) return "call";
            if (isA<Sequence>(stmt)) return "sequence";
            if (isA<LogRelationTimer>(stmt) || isA<LogTimer>(stmt) || isA<LogSize>(stmt)) return "profiling";
            return "other statement";
        }

        /** True if one rule reads a relation the other writes (inserts into one relation are fine). */
        static bool ruleConflict(const RuleTask& a, const RuleTask& b) {
            auto hits = [](const std::set<std::string>& x, const std::set<std::string>& y) {
                for (const auto& r : x) {
                    if (y.count(r) > 0) {
                        return true;
                    }
                }
                return false;
            };
            return hits(a.writes, b.reads) || hits(a.reads, b.writes);
        }

        /**
         * Emits a run of rule tasks. Rules go into one group as long as none conflicts with a rule
         * already in it, nor with a rule that runs alone and that it moves ahead of; such a conflict
         * closes the group, so conflicting rules keep their order. The rules that run alone follow
         * the group, in their order. A group of at least two rules, one of them a parallel loop,
         * becomes a souffle::RuleGroup; anything smaller is emitted as before.
         */
        void emitRuleRun(const std::vector<RuleTask>& run, std::ostream& out) {
            std::vector<RuleTask> group;
            std::vector<RuleTask> after;  // rules that run alone, after the group
            auto flush = [&]() {
                std::size_t loops = 0;
                for (const auto& t : group) {
                    loops += t.loop ? 1 : 0;
                }
                if (group.size() >= 2 && loops >= 1) {
                    std::vector<const Node*> stmts;
                    for (const auto& t : group) {
                        stmts.push_back(t.stmt);
                    }
                    emitPart(stmts, [&](std::ostream& o) { emitRuleGroup(group, o); }, out);
                    schedNote("groups");
                    schedNote("rules in groups", group.size());
                    schedNote("parallel loops in groups", loops);
                } else {
                    for (const auto& t : group) {
                        emitPart({t.stmt}, [&](std::ostream& o) { dispatch(*t.stmt, o); }, out);
                    }
                    schedNote("rule tasks alone (group of one, or no loop)", group.size());
                }
                group.clear();
                for (const auto& t : after) {
                    emitPart({t.stmt}, [&](std::ostream& o) { dispatch(*t.stmt, o); }, out);
                    schedNote(std::string("rule tasks alone: ") +
                              (batchSkipPlans.count(t.query) > 0 ? "batch-skip query" : "parallel, not splittable"));
                }
                after.clear();
            };
            for (const auto& t : run) {
                if (t.alone) {
                    after.push_back(t);
                    continue;
                }
                bool clash = false;
                for (const auto& g : group) {
                    clash = clash || ruleConflict(t, g);
                }
                for (const auto& a : after) {
                    clash = clash || ruleConflict(t, a);
                }
                if (clash) {
                    schedNote("conflicts (a new group started)");
                    flush();
                }
                group.push_back(t);
            }
            flush();
        }

        /**
         * One RuleGroup. Per rule: its partition, computed up front on the calling thread (empty if
         * the rule's outer conditions fail), its SplittingLoop on the group's state, and a per-thread
         * body task(mode) that creates the thread's operation contexts and calls loop.step(mode, ..).
         * Rules without a parallel loop become SerialTasks.
         */
        /** Type of the RuleGroup being emitted (souffle::RuleGroup, or BasicRuleGroup<N> when timed) */
        std::string ruleGroupType = "souffle::RuleGroup";

        void emitRuleGroup(const std::vector<RuleTask>& group, std::ostream& out) {
            out << "{\n";
            // live run data: the group is timed once per run (one clock read before, one after
            // its flushes) and each distinct target is sized once before and once after; the
            // group (BasicRuleGroup<N>) measures each member's thread time in ticks, and each
            // member gets its share of the group's wall time in proportion to its ticks, 1
            // evaluation and its share of its target's growth
            const bool live = !glb.config().has("no-live");
            // per member with a live id: (id, index of its target in liveTargets or -1, task index)
            std::vector<std::tuple<std::size_t, int, std::size_t>> liveMembers;
            std::vector<std::string> liveTargets;  // distinct countable targets
            std::vector<std::size_t> liveTargetUses;
            if (live) {
                for (std::size_t k = 0; k < group.size(); k++) {
                    if (group[k].dbg == nullptr) {
                        continue;
                    }
                    std::size_t liveId = 0;
                    const std::string target = liveRuleTarget(group[k].dbg->getMessage(), *group[k].query, liveId);
                    int ti = -1;
                    if (target.rfind("static_cast", 0) != 0) {
                        auto it = std::find(liveTargets.begin(), liveTargets.end(), target);
                        ti = static_cast<int>(it - liveTargets.begin());
                        if (it == liveTargets.end()) {
                            liveTargets.push_back(target);
                            liveTargetUses.push_back(0);
                        }
                        liveTargetUses[ti]++;
                    }
                    liveMembers.emplace_back(liveId, ti, k);
                }
            }
            if (!liveMembers.empty()) {
                out << "const std::int64_t liveGroup = souffle::live::groupBegin();\n";
                if (!liveTargets.empty()) {
                    out << "std::size_t liveN0[" << liveTargets.size() << "] = {};\n";
                }
                out << "if (liveGroup != 0) {\n";
                for (std::size_t j = 0; j < liveTargets.size(); j++) {
                    out << "liveN0[" << j << "] = souffle::live::sizeOf(" << liveTargets[j] << ");\n";
                }
                for (const auto& [liveId, ti, k] : liveMembers) {
                    out << "souffle::live::memberBegin(" << liveId << ", liveGroup);\n";
                }
                out << "}\n";
            }
            // the group's type; split output passes the group to its parts by this type
            ruleGroupType = liveMembers.empty() ? std::string("souffle::RuleGroup")
                                                : "souffle::BasicRuleGroup<" + std::to_string(group.size()) + ">";
            out << ruleGroupType << " ruleGroup;\n";
            // query buffers of the rules (serial rules and parallel loops): declared here, one per
            // target relation, flushed after the group's region. A loop that may run alone with
            // batch skip (its own parallel region, fn(3)) keeps its direct inserts.
            std::vector<std::pair<std::string, std::string>> groupFlushes;  // (relation, buffer)
            std::map<std::string, std::string> groupBufferOf;              // relation -> buffer
            std::size_t groupLocals = 0;
            for (std::size_t k = 0; k < group.size(); k++) {
                const auto& t = group[k];
                if (t.loop && (t.bs != nullptr || !bulkFeatureOn("group-loop-buffers"))) {
                    continue;
                }
                if (auto qb = planQueryBuffer(*t.query)) {
                    const auto& [name, buf, arity] = *qb;
                    const std::string relName = synthesiser.getRelationName(synthesiser.lookup(name));
                    auto it = groupBufferOf.find(relName);
                    if (it == groupBufferOf.end()) {
                        synthesiser.currentClass->addInclude("\"souffle/datastructure/BulkInsert.h\"");
                        const std::string bufName = buf + "_g";
                        const std::string bufType = "souffle::bulk::InsertBuffer<Tuple<RamDomain," + std::to_string(arity) + ">>";
                        out << bufType << " " << bufName << ";\n";
                        // split output: a member that becomes a part takes the buffer by reference
                        scopeLocals.emplace_back(bufType, bufName);
                        groupLocals++;
                        groupFlushes.emplace_back(relName, bufName);
                        it = groupBufferOf.emplace(relName, bufName).first;
                    }
                    groupQueryBuffers[t.query] = it->second;
                    schedNote(t.loop ? "group query buffers: parallel loops" : "group query buffers: serial rules");
                }
            }
            std::vector<std::string> tasks;
            for (std::size_t k = 0; k < group.size(); k++) {
                const auto& t = group[k];
                const std::string id = std::to_string(k);
                const std::string msgCode =
                        t.dbg != nullptr ? "signalHandler->setMsg(" + raw_str(t.dbg->getMessage()) + ");\n" : "";
                // split output: the rule's loop is set up in a part, which also sets the message
                if (!(t.loop && synthesiser.outlineParts)) {
                    out << msgCode;
                }
                if (!t.loop) {
                    out << "souffle::SerialTask rg_serial_" << id << ";\n";
                    out << "auto rg_task_" << id << " = [&](int mode) {\n";
                    out << "if (!rg_serial_" << id << ".take(mode)) return;\n";
                    // inside the group's parallel region an exception must not leave the thread
                    out << "try{\n";
                    // split output: the query may become a part; its hoisted buffer is a local
                    // (in scopeLocals for the whole group)
                    emitPart({t.stmt}, [&](std::ostream& o) { dispatch(*t.query, o); }, out, {}, "", true);
                    out << "} catch(std::exception &e) { signalHandler->error(e.what());}\n";
                    out << "};\n";
                    tasks.push_back("souffle::groupTask(rg_serial_" + id + ", rg_task_" + id + ")");
                    continue;
                }
                emitGroupLoop(*t.query, id, out, t.bs, msgCode);
                tasks.push_back("souffle::groupTask(rg_loop_" + id + ", rg_task_" + id + ")");
            }
            out << "ruleGroup.run(" << join(tasks, ",\n") << ");\n";
            scopeLocals.resize(scopeLocals.size() - groupLocals);
            // the hoisted query buffers, now that no rule of the group runs: flushes into different
            // relations together, into one relation one after another
            std::set<std::string> flushTargets;
            for (const auto& f : groupFlushes) {
                flushTargets.insert(f.first);
            }
            if (groupFlushes.size() >= 2 && flushTargets.size() == groupFlushes.size()) {
                out << "{\nsouffle::bulk::Group bulkGroup;\n";
                for (const auto& [rel, buf] : groupFlushes) {
                    out << "bulkGroup.flush(*" << rel << ", " << buf << ");\n";
                }
                out << "bulkGroup.run();\n}\n";
            } else {
                for (const auto& [rel, buf] : groupFlushes) {
                    out << "souffle::bulk::flush(*" << rel << ", " << buf << ");\n";
                }
            }
            for (const auto& t : group) {
                groupQueryBuffers.erase(t.query);
            }
            // batch-skip bookkeeping, once per query and in order, as in the sequential program
            for (std::size_t k = 0; k < group.size(); k++) {
                if (const auto* bs = group[k].bs) {
                    const std::string id = std::to_string(k);
                    out << "BS_PROF(" << bs->field << ".profQuery(rg_bsqs_" << id
                        << ", souffle::batchskip::nowNs() - rg_bsq0_" << id << ");)\n";
                    out << planBatchSkipGuard(*group[k].query) << bs->field << ".endQuery();\n";
                    schedNote("batch-skip queries in groups");
                }
            }
            if (!liveMembers.empty()) {
                out << "if (liveGroup != 0) {\nconst std::int64_t liveWall = souffle::live::groupWall(liveGroup);\n";
                out << "const std::uint64_t liveTicks = ruleGroup.costTotal();\n";
                for (std::size_t j = 0; j < liveTargets.size(); j++) {
                    out << "const std::size_t liveD" << j << " = souffle::live::grown(" << liveTargets[j]
                        << ", liveN0[" << j << "]) / " << liveTargetUses[j] << ";\n";
                }
                for (const auto& [liveId, ti, k] : liveMembers) {
                    out << "souffle::live::memberCost(" << liveId << ", liveWall, ruleGroup.cost(" << k
                        << "), liveTicks, " << liveMembers.size() << ", "
                        << (ti < 0 ? std::string("0") : "liveD" + std::to_string(ti)) << ");\n";
                }
                out << "}\n";
            }
            out << "}\n";
        }

        void emitGroupLoop(const Query& query, const std::string& id, std::ostream& out,
                const BatchSkipPlan* bs = nullptr, const std::string& msgCode = "") {
            // the outer filter's conditions, split as in emitPlainQuery: those that need no
            // operation context, and those checked with the setup's own contexts
            const Operation* next = &query.getOperation();
            VecOwn<Condition> requireCtx;
            VecOwn<Condition> freeOfCtx;
            if (const auto* filter = as<Filter>(query.getOperation())) {
                next = &filter->getOperation();
                for (auto const& cur : toConjunctionList(&filter->getCondition())) {
                    bool needContext = false;
                    visit(*cur, [&](const ExistenceCheck&) { needContext = true; });
                    visit(*cur, [&](const ProvenanceExistenceCheck&) { needContext = true; });
                    if (needContext) {
                        requireCtx.push_back(clone(cur));
                    } else {
                        freeOfCtx.push_back(clone(cur));
                    }
                }
            }
            preamble.str("");
            preamble.clear();
            preambleIssued = false;
            for (const ram::Relation* rel : synthesiser.getReferencedRelations(query.getOperation())) {
                preamble << "CREATE_OP_CONTEXT(" << synthesiser.getOpContextName(*rel);
                preamble << "," << synthesiser.getRelationName(*rel);
                preamble << "->createContext());\n";
                preamble << probeMemo(query, *rel);
            }
            preamble << headBatches(query);
            const std::string contexts = preamble.str();

            const auto* rel = synthesiser.lookup(as<RelationOperation>(next)->getRelation());
            const auto relName = synthesiser.getRelationName(rel);
            // batch skip: whether this query skips is decided before the group runs (useSkip reads
            // only the rule's state from earlier queries); the skipping form of an edge-delta query
            // whose outer loop is this scan runs in the group, any other skipping form alone
            const bool skipInGroup =
                    bs != nullptr && !bs->m.outerIsPayload && bs->m.outer == next && isA<ParallelScan>(next);
            std::string bsCode;  // whether the rule skips (batch skip)
            if (bs != nullptr) {
                const std::string bsOuter = synthesiser.getRelationName(
                        synthesiser.lookup(as<RelationOperation>(bs->m.outer)->getRelation()));
                out << "BS_PROF(const uint64_t rg_bsq0_" << id << " = souffle::batchskip::nowNs();)\n";
                bsCode = bs->field + ".useSkip(" + (bs->m.outerIsPayload ? "true" : "false") + ", " +
                         relSizeExpr(bsOuter) + ")";
                if (synthesiser.outlineParts) {
                    out << "bool rg_bsqs_" << id << " = false;\n";
                } else {
                    out << "const bool rg_bsqs_" << id << " = " << bsCode << ";\n";
                }
                schedNote(skipInGroup ? "batch-skip: skipping form in the group"
                                      : "batch-skip: skipping form alone");
            }
            // the partition of the rule: computed before the group runs
            std::stringstream prepS;
            prepS << "[&]() {\n";
            prepS << "auto mk = [&]() {\n";
            // the partition, also as one expression (it names the loop's type in an outlined task)
            std::string partExpr;
            if (const auto* piscan = as<ParallelIndexScan>(next)) {
                auto keys = isa->getSearchSignature(piscan);
                auto rangeBounds = getPaddedRangeBounds(
                        *rel, piscan->getRangePattern().first, piscan->getRangePattern().second);
                prepS << "auto range = " << relName << "->lowerUpperRange_" << keys << "("
                    << rangeBounds.first.str() << "," << rangeBounds.second.str() << ");\n";
                prepS << "return range.partition();\n";
                partExpr = relName + "->lowerUpperRange_" + toString(keys) + "(" + rangeBounds.first.str() +
                           "," + rangeBounds.second.str() + ").partition()";
            } else {
                prepS << "return " << relName << "->partition();\n";
                partExpr = relName + "->partition()";
            }
            prepS << "};\n";
            prepS << "using P = decltype(mk());\n";
            if (!freeOfCtx.empty()) {
                prepS << "if (!(";
                dispatch(*toCondition(freeOfCtx), prepS);
                prepS << ")) return P{};\n";
            }
            if (!requireCtx.empty()) {
                prepS << contexts;
                prepS << "if (!(";
                dispatch(*toCondition(requireCtx), prepS);
                prepS << ")) return P{};\n";
            }
            prepS << "return mk();\n";
            prepS << "}();\n";
            const std::string sink = planSinkFor(query);
            const std::string loopType = "souffle::SplittingLoop<std::decay_t<decltype(" + partExpr +
                                         ")>::value_type" + (sink.empty() ? "" : ", true") + ">";
            if (!synthesiser.outlineParts) {
                out << "auto rg_part_" << id << " = " << prepS.str();
                out << "souffle::SplittingLoop<std::decay_t<decltype(rg_part_" << id << ")>::value_type"
                    << (sink.empty() ? "" : ", true") << "> rg_loop_" << id << "(rg_part_" << id
                    << ", ruleGroup.state());\n";
                if (bs != nullptr && !skipInGroup) {
                    out << "rg_loop_" << id << ".setAlone(rg_bsqs_" << id << ");\n";
                }
                if (!sink.empty()) {
                    out << "rg_loop_" << id << ".setCostSink(" << sink << ");\n";
                }
            } else {
                // split output: the partition and the loop are set up in a part (the group's own
                // function stays small); the partition lives in the group's frame (the loop refers
                // to it), the loop on the heap, owned by the group
                const std::string partType = "std::decay_t<decltype(" + partExpr + ")>";
                const std::string ptr = "rg_part_ptr_" + id;
                const std::string raw = "rg_loop_raw_" + id;
                const std::string rawOut = "rg_loop_out_" + id;
                out << partType << " rg_part_" << id << ";\n";
                out << "void* " << raw << " = nullptr;\n";
                // the part's pointers, also as locals (the code stays in place if it uses a variable)
                out << "{\nvoid* " << ptr << " = &rg_part_" << id << ";\nvoid** " << rawOut << " = &" << raw
                    << ";\n";
                std::vector<PartParam> setupParams{
                        {"void*", ptr, ptr}, {"void**", rawOut, rawOut}, {ruleGroupType + "&", "ruleGroup", "ruleGroup"}};
                if (bs != nullptr) {
                    out << "bool* rg_bsqs_ptr_" << id << " = &rg_bsqs_" << id << ";\n";
                    setupParams.push_back({"bool*", "rg_bsqs_ptr_" + id, "rg_bsqs_ptr_" + id});
                }
                emitPart({&query},
                        [&](std::ostream& o) {
                            o << msgCode;
                            if (bs != nullptr) {
                                o << "*rg_bsqs_ptr_" << id << " = " << bsCode << ";\n";
                                o << "[[maybe_unused]] const bool rg_bsqs_" << id << " = *rg_bsqs_ptr_" << id << ";\n";
                            }
                            o << "auto& rg_part_" << id << " = *static_cast<" << partType << "*>(" << ptr << ");\n";
                            o << "rg_part_" << id << " = " << prepS.str();
                            o << "auto* rg_loop_" << id << " = new " << loopType << "(rg_part_" << id
                              << ", ruleGroup.state());\n";
                            if (bs != nullptr && !skipInGroup) {
                                o << "rg_loop_" << id << "->setAlone(rg_bsqs_" << id << ");\n";
                            }
                            if (!sink.empty()) {
                                o << "rg_loop_" << id << "->setCostSink(" << sink << ");\n";
                            }
                            o << "*" << rawOut << " = rg_loop_" << id << ";\n";
                        },
                        out, setupParams, "", true);
                out << "}\n";
                out << "std::unique_ptr<" << loopType << "> rg_loop_own_" << id << "(static_cast<" << loopType
                    << "*>(" << raw << "));\n";
                out << "auto& rg_loop_" << id << " = *rg_loop_own_" << id << ";\n";
            }
            out << "auto rg_task_" << id << " = [&](int mode) {\n";
            // split output: a large task body becomes a part; the group's locals it uses are
            // parameters (the loop through a pointer, its type named from the partition)
            std::vector<PartParam> taskParams{{"int", "mode", "mode"},
                    {"void*", "rg_loop_ptr_" + id, "&rg_loop_" + id}};
            if (bs != nullptr) {
                taskParams.push_back({"bool", "rg_bsqs_" + id, "rg_bsqs_" + id});
            }
            const std::string taskPrologue = "auto& rg_loop_" + id + " = *static_cast<" + loopType +
                                             "*>(rg_loop_ptr_" + id + ");\n";
            emitPart({&query}, [&](std::ostream& out) { emitGroupTask(query, id, next, bs, skipInGroup, contexts, out); },
                    out, taskParams, taskPrologue, true);
            out << "};\n";
        }

        /** The per-thread body of a rule of a RuleGroup (see emitGroupLoop) */
        void emitGroupTask(const Query& query, const std::string& id, const Operation* next,
                const BatchSkipPlan* bs, bool skipInGroup, const std::string& contexts, std::ostream& out) {
            if (bs != nullptr && !skipInGroup) {
                // mode 3: the skipping form on its own, with its own parallel region
                out << "if (mode == 3) {\n";
                emitBatchSkipQuery(query, *bs, out);
                out << "return;\n}\n";
            }
            if (skipInGroup) {
                out << "if (rg_bsqs_" << id << ") {\n";
                out << contexts;
                out << "souffle::batchskip::Local<" << bs->m.payloadCols.size() << "," << bs->routeArity
                    << "> bsl;\n";
                out << "rg_loop_" << id << ".step(mode, [&](auto& blk) {\n";
                out << "try{\n";
                out << "for(const auto& env0 : blk) {\n";
                emitEdgeSkipTuple(*bs, out);
                out << "}\n";
                out << "} catch(std::exception &e) { signalHandler->error(e.what());}\n";
                out << "});\n";
                out << bs->field << ".merge(bsl);\n";
                out << "return;\n}\n";
            }
            groupLoopName = "rg_loop_" + id;
            // a loop with a group query buffer pushes its tuples into it (flushed after the group)
            const auto hoisted = groupQueryBuffers.find(&query);
            if (hoisted != groupQueryBuffers.end()) {
                visit(query, [&](const Insert& ins) { bufferedInserts[&ins] = hoisted->second; });
            }
            dispatch(*next, out);
            if (hoisted != groupQueryBuffers.end()) {
                visit(query, [&](const Insert& ins) { bufferedInserts.erase(&ins); });
            }
            groupLoopName.clear();
        }

        /** Relations a statement of a merge run reads or writes (RAM names). */
        struct RunAccess {
            std::set<std::string> reads, writes;
            std::optional<std::pair<std::string, std::string>> merge;  // C++ names of dst, src
        };

        /** The access sets of a merge (bulk merge query), swap or clear; nullopt for anything else. */
        std::optional<RunAccess> runAccess(const Statement& stmt) const {
            RunAccess acc;
            if (const auto* query = as<Query>(stmt)) {
                // a set-layout merge (mergeFrom) is part of the run but stays out of the bulk group
                const bool setLayout = matchSetLayoutMerge(*query).has_value();
                auto m = setLayout ? std::nullopt : matchMerge(*query);
                // a copy between relations without bulk inserts stays an ordinary query, but in the
                // run: it no longer splits the merges before and after it into two groups
                if (!m && !setLayout && !(mergeRunsJoinOn() && plainCopy(*query))) {
                    return std::nullopt;
                }
                const auto* scan = as<Scan>(&query->getOperation());
                const auto* ins = as<Insert>(&scan->getOperation());
                acc.reads.insert(scan->getRelation());
                acc.writes.insert(ins->getRelation());
                acc.merge = m;
                return acc;
            }
            if (const auto* swap = as<Swap>(stmt)) {
                acc.writes.insert(swap->getFirstRelation());
                acc.writes.insert(swap->getSecondRelation());
                return acc;
            }
            if (const auto* clear = as<Clear>(stmt)) {
                acc.writes.insert(clear->getRelation());
                return acc;
            }
            return std::nullopt;
        }

        /** Env SOUFFLE_MERGE_RUN_JOIN=0 at compile time: copies of non-bulk relations end a merge run, as before. */
        static bool mergeRunsJoinOn() {
            static const bool on = [] {
                const char* e = std::getenv("SOUFFLE_MERGE_RUN_JOIN");
                return e == nullptr || std::string(e) != "0";
            }();
            return on;
        }

        bool mergeSwapOrClear(const Statement& stmt) const {
            return runAccess(stmt).has_value();
        }

        /** True if a and b touch a common relation that at least one of them writes. */
        static bool conflict(const RunAccess& a, const RunAccess& b) {
            auto hits = [](const std::set<std::string>& x, const std::set<std::string>& y) {
                for (const auto& r : x) {
                    if (y.count(r) > 0) {
                        return true;
                    }
                }
                return false;
            };
            return hits(a.writes, b.writes) || hits(a.writes, b.reads) || hits(a.reads, b.writes);
        }

        /**
         * Emit statements [i, j) of a run of merges, swaps and clears. Every merge that does not
         * conflict with the statements kept before it, nor with the merges already in the group,
         * moves into one souffle::bulk::Group and runs concurrently with the others. The other
         * statements follow in their original order.
         */
        void emitMergeRun(const std::vector<Statement*>& stmts, std::size_t i, std::size_t j, std::ostream& out) {
            std::vector<RunAccess> group;
            std::vector<std::pair<const Statement*, RunAccess>> kept;
            for (std::size_t k = i; k < j; k++) {
                auto acc = *runAccess(*stmts[k]);
                bool movable = acc.merge.has_value();
                for (const auto& kp : kept) {
                    movable = movable && !conflict(acc, kp.second);
                }
                for (const auto& g : group) {
                    movable = movable && !conflict(acc, g);
                }
                if (movable) {
                    group.push_back(acc);
                } else {
                    kept.emplace_back(&*stmts[k], acc);
                }
            }
            if (group.size() < 2) {
                kept.clear();
                for (std::size_t k = i; k < j; k++) {
                    kept.emplace_back(&*stmts[k], *runAccess(*stmts[k]));
                }
                emitKept(kept, out);
                return;
            }
            // clears of @new relations that follow their swap with the @delta relation: clearing
            // the @delta relation before the swap is the same, and it can then run as a task of
            // the merge group (instead of a ClearGroup region of its own after the swaps)
            std::vector<std::string> groupClears;
            if (clearsInMergeGroupOn()) {
                for (std::size_t a = 0; a < kept.size(); a++) {
                    const auto* clear = as<Clear>(kept[a].first);
                    if (clear == nullptr) {
                        continue;
                    }
                    const std::string& n = clear->getRelation();
                    const auto* rel = synthesiser.lookup(n);
                    if (n.rfind("@new_", 0) != 0 || !rel->isTemp() || !bulkCapable(*rel)) {
                        continue;
                    }
                    // the swap of n before the clear, and nothing else on n in between
                    std::optional<std::size_t> sw;
                    bool ok = true;
                    for (std::size_t b = a; b-- > 0;) {
                        const auto* swap = as<Swap>(kept[b].first);
                        if (swap != nullptr && (swap->getFirstRelation() == n || swap->getSecondRelation() == n)) {
                            sw = b;
                            break;
                        }
                        if (kept[b].second.reads.count(n) > 0 || kept[b].second.writes.count(n) > 0) {
                            ok = false;
                            break;
                        }
                    }
                    if (!ok || !sw) {
                        continue;
                    }
                    const auto* swap = as<Swap>(kept[*sw].first);
                    const std::string d =
                            swap->getFirstRelation() == n ? swap->getSecondRelation() : swap->getFirstRelation();
                    if (d.rfind("@delta_", 0) != 0) {
                        continue;
                    }
                    // the @delta relation is untouched by the merges and by the statements before the swap
                    RunAccess dAcc;
                    dAcc.writes.insert(d);
                    for (const auto& g : group) {
                        ok = ok && !conflict(dAcc, g);
                    }
                    for (std::size_t b = 0; b < *sw && ok; b++) {
                        ok = !conflict(dAcc, kept[b].second);
                    }
                    if (!ok) {
                        continue;
                    }
                    groupClears.push_back(synthesiser.getRelationName(synthesiser.lookup(d)));
                    kept.erase(kept.begin() + static_cast<std::ptrdiff_t>(a));
                    a--;
                }
            }
            synthesiser.currentClass->addInclude("\"souffle/datastructure/BulkInsert.h\"");
            out << "{\nsouffle::bulk::Group bulkGroup(souffle::bulk::Group::Merges);\n";
            for (const auto& g : group) {
                out << "bulkGroup.merge(*" << g.merge->first << ", *" << g.merge->second << ");\n";
            }
            for (const auto& c : groupClears) {
                out << "bulkGroup.clearKeepNodes(*" << c << ");\n";
            }
            out << "bulkGroup.run();\n}\n";
            emitKept(kept, out);
        }

        /**
         * Env SOUFFLE_CLEAR_IN_MERGE_GROUP=0 at compile time: the clears of a merge run stay after
         * the swaps (in a ClearGroup), as before.
         */
        static bool clearsInMergeGroupOn() {
            static const bool on = [] {
                const char* e = std::getenv("SOUFFLE_CLEAR_IN_MERGE_GROUP");
                return e == nullptr || std::string(e) != "0";
            }();
            return on;
        }

        /**
         * The statements of a merge run that stay out of the bulk group, in order. A clear of a
         * direct B-tree relation that conflicts with no later statement moves to the end, where
         * all such clears run as concurrent tasks (souffle::bulk::ClearGroup): freeing the nodes
         * of several relations at the same time. Other relations (e.g. set layouts, which hand
         * their memory back to the system) keep their clear in place: concurrent unmaps were
         * slower than one after another.
         */
        void emitKept(const std::vector<std::pair<const Statement*, RunAccess>>& kept, std::ostream& out) {
            std::vector<const Statement*> late;
            for (std::size_t a = 0; a < kept.size(); a++) {
                const auto* clear = as<Clear>(kept[a].first);
                bool movable = clear != nullptr && bulkCapable(*synthesiser.lookup(clear->getRelation()));
                for (std::size_t b = a + 1; b < kept.size() && movable; b++) {
                    movable = !conflict(kept[a].second, kept[b].second);
                }
                if (movable) {
                    late.push_back(kept[a].first);
                } else {
                    dispatch(*kept[a].first, out);
                }
            }
            if (late.size() < 2) {
                for (const auto* st : late) {
                    dispatch(*st, out);
                }
                return;
            }
            synthesiser.currentClass->addInclude("\"souffle/datastructure/BulkInsert.h\"");
            out << "{\nsouffle::bulk::ClearGroup clearGroup;\n";
            for (const auto* st : late) {
                std::stringstream body;
                dispatch(*st, body);
                if (body.str().find_first_not_of(" \n") == std::string::npos) {
                    continue;
                }
                out << "clearGroup.add([&]() {\n" << body.str() << "});\n";
            }
            out << "clearGroup.run();\n}\n";
        }

        void visit_(type_identity<Parallel>, const Parallel& parallel, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            auto stmts = parallel.getStatements();

            // special handling cases
            if (stmts.empty()) {
                PRINT_END_COMMENT(out);
                return;
            }

            // a single statement => save the overhead
            if (stmts.size() == 1) {
                dispatch(*stmts[0], out);
                PRINT_END_COMMENT(out);
                return;
            }

            // more than one => parallel sections

            // start parallel section
            out << "SECTIONS_START;\n";

            // put each thread in another section
            for (const auto& cur : stmts) {
                out << "SECTION_START;\n";
                dispatch(*cur, out);
                out << "SECTION_END\n";
            }

            // done
            out << "SECTIONS_END;\n";
            PRINT_END_COMMENT(out);
        }

        /** C++ initializer of a directive map. */
        static void printDirectiveMap(const std::map<std::string, std::string>& registry, std::ostream& out) {
            out << "std::map<std::string, std::string> directiveMap({";
            bool first = true;
            for (const auto& [key, value] : registry) {
                out << (first ? "" : ",") << "{" << raw_str(key) << "," << raw_str(value) << "}";
                first = false;
            }
            out << "});\n";
        }

        void visit_(type_identity<Loop>, const Loop& loop, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            if (auto streams = synthesiser.streamLoops.find(&loop); streams != synthesiser.streamLoops.end()) {
                // streamed outputs: start them with the tuples found before the loop
                for (const IO* io : streams->second) {
                    const std::string relName = synthesiser.getRelationName(synthesiser.lookup(io->getRelation()));
                    out << "if (performIO) {\ntry {";
                    printDirectiveMap(io->getDirectives(), out);
                    out << R"_(if (outputDirectory == "-"){directiveMap["IO"] = "stdout"; directiveMap["headers"] = "true";})_";
                    out << "\n";
                    out << R"_(else if (!outputDirectory.empty()) {directiveMap["output-dir"] = outputDirectory;})_";
                    out << "\n";
                    const std::size_t id = synthesiser.streamIds.at(io);
                    out << "if (asyncIO.streamBegin(" << id << ", directiveMap, symTable, recordTable)) {\n";
                    out << "asyncIO.streamAppend(" << id << ", *" << relName << ");\n";
                    out << "}\n";
                    out << "} catch (std::exception& e) {asyncIO.exitWithError(e.what());}\n}\n";
                }
            }
            const auto buffers = planInsertBuffers(loop);
            if (!buffers.empty()) {
                synthesiser.currentClass->addInclude("\"souffle/datastructure/BulkInsert.h\"");
                out << "{\n";
                for (const auto& [name, buf, arity] : buffers) {
                    out << "souffle::bulk::InsertBuffer<Tuple<RamDomain," << arity << ">> " << buf << ";\n";
                    scopeLocals.emplace_back(
                            "souffle::bulk::InsertBuffer<Tuple<RamDomain," + std::to_string(arity) + ">>", buf);
                }
            }
            const auto skipRules = planBatchSkip(loop);
            const auto fpTables = fpTablePlans;
            for (const auto& [field, msg] : skipRules) {
                out << field << ".begin(" << raw_str(ruleLabel(msg)) << ");\n";
            }
            for (const auto& t : fpTables) {
                out << t.field << ".begin(" << t.ruleField << ".fpMode() && " << t.ruleField << ".active());\n";
            }
            // --autoplan: a round counter that tells the chooser sites of this loop when a new
            // round starts (the delta relations keep their addresses across rounds)
            bool roundCounter = false;
            if (glb.config().has("autoplan")) {
                visit(loop.getBody(), [&](const PlanChoice&) { roundCounter = true; });
            }
            if (roundCounter) {
                planRoundVars.push_back("autoplanRound" + std::to_string(planRoundVars.size()));
                out << "{\nstd::uint64_t " << planRoundVars.back() << " = 0;\n";
                scopeLocals.emplace_back("std::uint64_t", planRoundVars.back());
            }
            out << "iter = 0;\n";
            // team of each round from the wall time of the round before (RoundTeam.h)
            out << "souffle::roundteam::loopBegin();\n";
            out << "for(;;) {\n";
            if (roundCounter) {
                out << "++" << planRoundVars.back() << ";\n";
            }
            loopDepth++;
            for (const auto& t : fpTables) {
                emitFpTableUpdate(t, out);
            }
            dispatch(loop.getBody(), out);
            loopDepth--;
            if (!glb.config().has("no-live")) {
                out << "if (souffle::live::on()) souffle::live::iterEnd(iter);\n";
            }
            out << "souffle::roundteam::roundEnd();\n";
            out << "iter++;\n";
            out << "}\n";
            out << "souffle::roundteam::loopEnd();\n";
            out << "iter = 0;\n";
            for (const auto& t : fpTables) {
                out << t.field << ".finish(" << raw_str(t.label) << ", " << t.ruleField << ".statsOn());\n";
            }
            if (roundCounter) {
                out << "}\n";
                planRoundVars.pop_back();
                scopeLocals.pop_back();
            }
            for (const auto& [field, msg] : skipRules) {
                out << field << ".finish();\n";
            }
            if (!buffers.empty()) {
                out << "}\n";
                scopeLocals.resize(scopeLocals.size() - buffers.size());
            }
            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<Assign>, const Assign& assign, std::ostream& out) override {
            if (assign.isInit()) {
                out << "auto ";
            }
            dispatch(assign.getVariable(), out);
            out << " = ";
            dispatch(assign.getValue(), out);
            assign.getValue();
            out << ";\n";
        }

        void visit_(type_identity<Swap>, const Swap& swap, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            const std::string& deltaKnowledge =
                    synthesiser.getRelationName(synthesiser.lookup(swap.getFirstRelation()));
            const std::string& newKnowledge =
                    synthesiser.getRelationName(synthesiser.lookup(swap.getSecondRelation()));

            out << "std::swap(" << deltaKnowledge << ", " << newKnowledge << ");\n";
            if (!glb.config().has("no-live") &&
                    liveSizeCheap(*synthesiser.lookup(swap.getFirstRelation()))) {
                out << "if (souffle::live::on()) souffle::live::noteDelta("
                    << raw_str(swap.getFirstRelation()) << ", " << deltaKnowledge << "->size());\n";
            }
            if (auto streams = synthesiser.streamSwaps.find(&swap); streams != synthesiser.streamSwaps.end()) {
                // streamed outputs: this round's new tuples
                out << "try {\n";
                for (const IO* io : streams->second) {
                    out << "asyncIO.streamAppend(" << synthesiser.streamIds.at(io) << ", *" << deltaKnowledge
                        << ");\n";
                }
                out << "} catch (std::exception& e) {asyncIO.exitWithError(e.what());}\n";
            }
            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<MergeExtend>, const MergeExtend& extend, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            out << synthesiser.getRelationName(synthesiser.lookup(extend.getSourceRelation())) << "->"
                << "extendAndInsert("
                << "*" << synthesiser.getRelationName(synthesiser.lookup(extend.getTargetRelation()))
                << ");\n";
            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<Exit>, const Exit& exit, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            if (auto it = flushBeforeExit.find(&exit); it != flushBeforeExit.end()) {
                // each buffer belongs to its own relation, so the flushes are independent
                const bool group = it->second.size() > 1 && bulkFeatureOn("bulk-groups");
                if (group) {
                    out << "{\nsouffle::bulk::Group bulkGroup;\n";
                }
                for (const auto& [relName, buf] : it->second) {
                    out << (group ? "bulkGroup.flush(*" : "souffle::bulk::flush(*") << relName << ", " << buf
                        << ");\n";
                }
                if (group) {
                    out << "bulkGroup.run();\n}\n";
                }
            }
            out << "if(";
            dispatch(exit.getCondition(), out);
            out << ") break;\n";
            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<Call>, const Call& call, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            out << "{\n";
            out << " std::vector<RamDomain> args, ret;\n";
            const bool live = !glb.config().has("no-live");
            if (live) {
                out << "if (souffle::live::on()) souffle::live::stratumBegin(" << raw_str(call.getName())
                    << ");\n";
            }
            out << synthesiser.convertStratumIdent(call.getName()) << ".run(args, ret);\n";
            if (live) {
                out << "if (souffle::live::on()) souffle::live::stratumEnd(" << raw_str(call.getName())
                    << ");\n";
            }
            out << "}\n";
            PRINT_END_COMMENT(out);
        }

        void visit_(
                type_identity<LogRelationTimer>, const LogRelationTimer& timer, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            // create local scope for name resolution
            out << "{\n";

            const std::string ext = fileExtension(glb.config().get("profile"));

            const auto* rel = synthesiser.lookup(timer.getRelation());
            auto relName = synthesiser.getRelationName(rel);

            out << "\tLogger logger(" << raw_str(timer.getMessage()) << ",iter, [&](){return " << relSizeExpr(relName)
                << ";});\n";
            // insert statement to be measured
            dispatch(timer.getStatement(), out);

            // done
            out << "}\n";
            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<LogTimer>, const LogTimer& timer, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            // create local scope for name resolution
            out << "{\n";

            const std::string ext = fileExtension(glb.config().get("profile"));

            // create local timer
            out << "\tLogger logger(" << raw_str(timer.getMessage()) << ",iter);\n";
            // insert statement to be measured
            dispatch(timer.getStatement(), out);

            // done
            out << "}\n";
            PRINT_END_COMMENT(out);
        }

        /**
         * Live run data: registers a rule version and returns the pointer the live hooks count
         * tuples on (LiveStats.h): its insert buffer, its target relation if its size is cheap,
         * else a null NoSize pointer (time and evaluations only).
         */
        std::string liveRuleTarget(const std::string& message, const Node& stmt, std::size_t& id) {
            std::string target;
            std::string buffer;
            visit(stmt, [&](const Insert& ins) {
                if (target.empty()) {
                    target = ins.getRelation();
                    if (auto it = bufferedInserts.find(&ins); it != bufferedInserts.end()) {
                        buffer = it->second;
                    }
                }
            });
            id = synthesiser.liveRules.size();
            synthesiser.liveRules.emplace_back(target, message);
            if (!buffer.empty()) {
                // insert buffer (flushed after the rule): count the candidates it received
                return "&" + buffer;
            }
            if (!target.empty() && liveSizeCheap(*synthesiser.lookup(target))) {
                return "&*" + synthesiser.getRelationName(synthesiser.lookup(target));
            }
            return "static_cast<const souffle::live::NoSize*>(nullptr)";
        }

        void visit_(type_identity<DebugInfo>, const DebugInfo& dbg, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            out << "signalHandler->setMsg(";
            out << raw_str(dbg.getMessage());
            out << ");\n";

            // live run data: time and tuples of this rule version (LiveStats.h); plain values, no
            // scope object (no cleanup path in the generated function)
            const bool live = !glb.config().has("no-live");
            std::string liveTarget;
            if (live) {
                std::size_t id = 0;
                liveTarget = liveRuleTarget(dbg.getMessage(), dbg.getStatement(), id);
                out << "{const auto liveRule = souffle::live::ruleBegin(" << id << ", " << liveTarget << ");\n";
            }

            // insert statements of the rule
            dispatch(dbg.getStatement(), out);
            if (live) {
                out << "souffle::live::ruleEnd(liveRule, " << liveTarget << ");}\n";
            }
            PRINT_END_COMMENT(out);
        }

        // -- operations --

        void visit_(
                type_identity<NestedOperation>, const NestedOperation& nested, std::ostream& out) override {
            dispatch(nested.getOperation(), out);
            if (glb.config().has("profile") && glb.config().has("profile-frequency") &&
                    !nested.getProfileText().empty()) {
                out << "freqs[" << synthesiser.lookupFreqIdx(nested.getProfileText()) << "]++;\n";
            }
        }

        void visit_(type_identity<TupleOperation>, const TupleOperation& search, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            visit_(type_identity<NestedOperation>(), search, out);
            PRINT_END_COMMENT(out);
        }

        /**
         * Whether the outer loop of a parallel scan may run as a souffle::SplittingLoop, which
         * calls the loop body on sub-ranges of the partition chunks. A Break directly in the
         * outer loop would then leave the current sub-range instead of the current chunk, so
         * loops containing a Break keep the plain chunk loop.
         */
        bool splittable(const TupleOperation& op) {
            if (glb.config().has("no-split-loops")) {
                return false;
            }
            bool found = false;
            visit(op, [&](const Break&) { found = true; });
            return !found;
        }

        /** Emits the parallel region of a scan over "part" as a souffle::SplittingLoop. */
        void emitSplittingLoop(const TupleOperation& op, std::ostream& out) {
            if (!groupLoopName.empty()) {
                // a rule of a RuleGroup: the per-thread body, inside the group's parallel region
                out << preamble.str();
                out << groupLoopName << ".step(mode, [&](auto& blk) {\n";
                out << "try{\n";
                out << "for(auto o0 = blk.begin(); o0 != blk.end(); ++o0) {\n";
                out << "const auto& env0 = *o0;\n";
                innerSplitSite = true;
                visit_(type_identity<TupleOperation>(), op, out);
                innerSplitSite = false;
                out << "}\n";
                out << "} catch(std::exception &e) { signalHandler->error(e.what());}\n";
                out << "});\n";
                return;
            }
            out << "souffle::SplittingLoop<std::decay_t<decltype(part)>::value_type"
                << (planSinkCode.empty() ? "" : ", true") << "> loop(part);\n";
            if (!planSinkCode.empty()) {
                out << "loop.setCostSink(" << planSinkCode << ");\n";
            }
            out << "PARALLEL_START_IF(souffle::parallelWorthIt(part))\n";
            out << preamble.str();
            out << "loop.run([&](auto& blk) {\n";
            out << "try{\n";
            out << "for(auto o0 = blk.begin(); o0 != blk.end(); ++o0) {\n";
            out << "const auto& env0 = *o0;\n";
            innerSplitSite = true;
            visit_(type_identity<TupleOperation>(), op, out);
            innerSplitSite = false;

            out << "}\n";
            out << "} catch(std::exception &e) { signalHandler->error(e.what());}\n";
            out << "});\n";
        }

        void visit_(type_identity<ParallelScan>, const ParallelScan& pscan, std::ostream& out) override {
            const auto* rel = synthesiser.lookup(pscan.getRelation());
            const auto& relName = synthesiser.getRelationName(rel);

            assert(pscan.getTupleId() == 0 && "not outer-most loop");

            assert(rel->getArity() > 0 && "AstToRamTranslator failed/no parallel scans for nullaries");

            assert(!preambleIssued && "only first loop can be made parallel");
            preambleIssued = true;

            PRINT_BEGIN_COMMENT(out);

            if (!groupLoopName.empty()) {
                emitSplittingLoop(pscan, out);  // partition and loop are set up by emitGroupLoop
                PRINT_END_COMMENT(out);
                return;
            }
            out << "auto part = " << relName << "->partition();\n";
            if (splittable(pscan)) {
                emitSplittingLoop(pscan, out);
            } else {
                out << "PARALLEL_START_IF(souffle::parallelWorthIt(part))\n";
                out << preamble.str();
                out << R"cpp(
                       #if defined _OPENMP && _OPENMP < 200805
                               auto count = std::distance(part.begin(), part.end());
                               auto base = part.begin();
                               pfor_nowait(int index  = 0; index < count; index++) {
                                   auto it = base + index;
                       #else
                               pfor_nowait(auto it = part.begin(); it < part.end(); it++) {
                       #endif
                       )cpp";
                out << "try{\n";
                out << "for(const auto& env0 : *it) {\n";

                visit_(type_identity<TupleOperation>(), pscan, out);

                out << "}\n";
                out << "} catch(std::exception &e) { signalHandler->error(e.what());}\n";
                out << "}\n";
            }

            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<Scan>, const Scan& scan, std::ostream& out) override {
            const auto* rel = synthesiser.lookup(scan.getRelation());
            auto relName = synthesiser.getRelationName(rel);
            auto id = scan.getTupleId();

            PRINT_BEGIN_COMMENT(out);

            assert(rel->getArity() > 0 && "AstToRamTranslator failed/no scans for nullaries");

            out << "for(const auto& env" << id << " : "
                << "*" << relName << ") {\n";

            visit_(type_identity<TupleOperation>(), scan, out);

            out << "}\n";

            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<IfExists>, const IfExists& ifexists, std::ostream& out) override {
            const auto* rel = synthesiser.lookup(ifexists.getRelation());
            auto relName = synthesiser.getRelationName(rel);
            auto identifier = ifexists.getTupleId();

            assert(rel->getArity() > 0 && "AstToRamTranslator failed/no ifexists for nullaries");

            PRINT_BEGIN_COMMENT(out);

            out << "for(const auto& env" << identifier << " : "
                << "*" << relName << ") {\n";
            out << "if( ";

            dispatch(ifexists.getCondition(), out);

            out << ") {\n";

            visit_(type_identity<TupleOperation>(), ifexists, out);

            out << "break;\n";
            out << "}\n";
            out << "}\n";

            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<ParallelIfExists>, const ParallelIfExists& pifexists,
                std::ostream& out) override {
            const auto* rel = synthesiser.lookup(pifexists.getRelation());
            auto relName = synthesiser.getRelationName(rel);

            assert(pifexists.getTupleId() == 0 && "not outer-most loop");

            assert(rel->getArity() > 0 && "AstToRamTranslator failed/no parallel ifexists for nullaries");

            assert(!preambleIssued && "only first loop can be made parallel");
            preambleIssued = true;

            PRINT_BEGIN_COMMENT(out);

            out << "auto part = " << relName << "->partition();\n";
            out << "PARALLEL_START_IF(souffle::parallelWorthIt(part))\n";
            out << preamble.str();
            out << R"cpp(
                   #if defined _OPENMP && _OPENMP < 200805
                           auto count = std::distance(part.begin(), part.end());
                           auto base = part.begin();
                           pfor_nowait(int index  = 0; index < count; index++) {
                               auto it = base + index;
                   #else
                           pfor_nowait(auto it = part.begin(); it < part.end(); it++) {
                   #endif
                   )cpp";
            out << "try{\n";
            out << "for(const auto& env0 : *it) {\n";
            out << "if( ";

            dispatch(pifexists.getCondition(), out);

            out << ") {\n";

            visit_(type_identity<TupleOperation>(), pifexists, out);

            out << "break;\n";
            out << "}\n";
            out << "}\n";
            out << "} catch(std::exception &e) { signalHandler->error(e.what());}\n";
            out << "}\n";

            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<IndexScan>, const IndexScan& iscan, std::ostream& out) override {
            const auto* rel = synthesiser.lookup(iscan.getRelation());
            auto relName = synthesiser.getRelationName(rel);
            auto identifier = iscan.getTupleId();
            auto keys = isa->getSearchSignature(&iscan);

            const auto& rangePatternLower = iscan.getRangePattern().first;
            const auto& rangePatternUpper = iscan.getRangePattern().second;

            assert(0 < rel->getArity() && "AstToRamTranslator failed/no index scans for nullaries");

            PRINT_BEGIN_COMMENT(out);
            auto ctxName = "READ_OP_CONTEXT(" + synthesiser.getOpContextName(*rel) + ")";
            auto rangeBounds = getPaddedRangeBounds(*rel, rangePatternLower, rangePatternUpper);

            out << "auto range = " << relName << "->"
                << "lowerUpperRange_" << keys << "(" << rangeBounds.first.str() << ","
                << rangeBounds.second.str() << "," << ctxName << ");\n";
            const bool innerSplit = innerSplitSite && identifier == 1 &&
                    Relation::getSynthesiserRelation(*rel, isa->getIndexSelection(rel->getName()))
                                    ->getTypeName()
                                    .rfind("t_btree_", 0) == 0;
            if (innerSplit) {
                // the first inner range of a SplittingLoop body: an idle thread can take the second
                // half of what is left of it (one outer tuple with a large inner range is otherwise
                // a piece of work nobody can share)
                out << "auto isI = range.begin(); auto isE = range.end();\n";
                out << "blk.adoptInner(isI, isE);\n";
                out << "std::size_t isK = 0; std::uint64_t isT0 = 0; bool isOn = true;\n";
                out << "const std::size_t isS = std::decay_t<decltype(blk)>::loop_type::innerSplitStride();\n";
                out << "isOn = isS > 0;\n";
                out << "for(; isI != isE; ++isI) {\n";
                out << "if (isOn && ++isK % isS == 0 && blk.idleWaiting()) isOn = blk.splitInner(o0, isI, isE, isK - isS, isT0);\n";
                out << "const auto& env" << identifier << " = *isI;\n";
            } else {
                out << "for(const auto& env" << identifier << " : range) {\n";
            }

            visit_(type_identity<TupleOperation>(), iscan, out);

            out << "}\n";
            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<EstimateJoinSize>, const EstimateJoinSize& estimateJoinSize,
                std::ostream& out) override {
            const auto* rel = synthesiser.lookup(estimateJoinSize.getRelation());
            auto relName = synthesiser.getRelationName(rel);
            auto keys = isa->getSearchSignature(&estimateJoinSize);

            std::size_t indexNumber = 0;
            if (!keys.empty()) {
                indexNumber = isa->getIndexSelection(estimateJoinSize.getRelation()).getLexOrderNum(keys);
            }

            auto relationType =
                    Relation::getSynthesiserRelation(*rel, isa->getIndexSelection(rel->getName()));
            const std::string& type = relationType->getTypeName();
            auto indexName = relName + (type == "t_eqrel" ? "->ind" : "->ind_" + std::to_string(indexNumber));

            bool onlyConstants = true;
            for (auto col : estimateJoinSize.getKeyColumns()) {
                if (estimateJoinSize.getConstantsMap().count(col) == 0) {
                    onlyConstants = false;
                    break;
                }
            }

            // create a copy of the map to the real numeric constants
            std::map<std::size_t, RamDomain> keyConstants;
            for (auto [k, constant] : estimateJoinSize.getConstantsMap()) {
                RamDomain value;
                if (const auto* signedConstant = as<ram::SignedConstant>(constant)) {
                    value = ramBitCast<RamDomain>(signedConstant->getValue());
                } else if (const auto* stringConstant = as<ram::StringConstant>(constant)) {
                    value = ramBitCast<RamDomain>(
                            synthesiser.convertSymbol2Idx(stringConstant->getConstant()));
                } else if (const auto* unsignedConstant = as<ram::UnsignedConstant>(constant)) {
                    value = ramBitCast<RamDomain>(unsignedConstant->getValue());
                } else if (const auto* floatConstant = as<ram::FloatConstant>(constant)) {
                    value = ramBitCast<RamDomain>(floatConstant->getValue());
                } else {
                    fatal("Something went wrong. Should have gotten a constant!");
                }

                keyConstants[k] = value;
            }
            std::stringstream columnsStream;
            columnsStream << estimateJoinSize.getKeyColumns();
            std::string columns = columnsStream.str();

            std::stringstream constantsStream;
            constantsStream << "{";
            bool first = true;
            for (auto& [k, constant] : estimateJoinSize.getConstantsMap()) {
                if (first) {
                    first = false;
                } else {
                    constantsStream << ",";
                }
                constantsStream << k << "->" << *constant;
            }
            constantsStream << "}";
            std::string constants = stringify(constantsStream.str());

            std::string profilerText =
                    (estimateJoinSize.isRecursiveRelation() ? stringify("@recursive-estimate-join-size;" +
                                                                        estimateJoinSize.getRelation() + ";" +
                                                                        columns + ";" + constants)
                                                            : stringify("@non-recursive-estimate-join-size;" +
                                                                        estimateJoinSize.getRelation() + ";" +
                                                                        columns + ";" + constants));

            PRINT_BEGIN_COMMENT(out);
            auto ctxName = "READ_OP_CONTEXT(" + synthesiser.getOpContextName(*rel) + ")";
            out << "{\n";
            out << "double total = 0;\n";
            out << "double duplicates = 0;\n";

            out << "if (!" << indexName << ".empty()) {\n";
            out << "bool first = true;\n";
            out << "auto prev = *" << indexName << ".begin();\n";
            out << "for(const auto& tup : " << indexName << ") {\n";
            out << "    bool matchesConstants = true;\n";
            for (auto& [k, constant] : keyConstants) {
                if (rel->getArity() > 6) {
                    out << "matchesConstants &= (tup[0][" << k << "] == " << constant << ");\n";
                } else {
                    out << "matchesConstants &= (tup[" << k << "] == " << constant << ");\n";
                }
            }
            out << "if (!matchesConstants) {\n";
            out << "    continue;\n";
            out << "}\n";
            out << "if (first) { first = false; }\n";
            out << "else {\n";
            out << "    bool matchesPrev = true;\n";
            for (auto k : estimateJoinSize.getKeyColumns()) {
                if (rel->getArity() > 6) {
                    out << "matchesPrev &= (tup[0][" << k << "] == prev[0][" << k << "]);\n";
                } else {
                    out << "matchesPrev &= (tup[" << k << "] == prev[" << k << "]);\n";
                }
            }
            out << "if (matchesPrev) { ++duplicates; }\n";
            out << "}\n";
            out << "prev = tup; ++total;\n";
            out << "\n";
            out << "}\n";
            out << "}\n";
            out << "double joinSize = ("
                << (onlyConstants ? "total" : "total / std::max(1.0, (total - duplicates))") << ");\n";
            if (estimateJoinSize.isRecursiveRelation()) {
                out << "ProfileEventSingleton::instance().makeRecursiveCountEvent(\"" << profilerText
                    << "\", joinSize, iter);\n";
            } else {
                out << "ProfileEventSingleton::instance().makeNonRecursiveCountEvent(\"" << profilerText
                    << "\", joinSize);\n";
            }
            out << "}\n";
            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<ParallelIndexScan>, const ParallelIndexScan& piscan,
                std::ostream& out) override {
            const auto* rel = synthesiser.lookup(piscan.getRelation());
            auto relName = synthesiser.getRelationName(rel);
            auto keys = isa->getSearchSignature(&piscan);

            const auto& rangePatternLower = piscan.getRangePattern().first;
            const auto& rangePatternUpper = piscan.getRangePattern().second;

            assert(piscan.getTupleId() == 0 && "not outer-most loop");

            assert(0 < rel->getArity() && "AstToRamTranslator failed/no parallel index scan for nullaries");

            assert(!preambleIssued && "only first loop can be made parallel");
            preambleIssued = true;

            PRINT_BEGIN_COMMENT(out);
            if (!groupLoopName.empty()) {
                emitSplittingLoop(piscan, out);  // range, partition and loop: see emitGroupLoop
                PRINT_END_COMMENT(out);
                return;
            }
            auto rangeBounds = getPaddedRangeBounds(*rel, rangePatternLower, rangePatternUpper);
            out << "auto range = " << relName
                << "->"
                // TODO (b-scholz): context may be missing here?
                << "lowerUpperRange_" << keys << "(" << rangeBounds.first.str() << ","
                << rangeBounds.second.str() << ");\n";
            out << "auto part = range.partition();\n";
            if (splittable(piscan)) {
                emitSplittingLoop(piscan, out);
            } else {
                out << "PARALLEL_START_IF(souffle::parallelWorthIt(part))\n";
                out << preamble.str();
                out << R"cpp(
                       #if defined _OPENMP && _OPENMP < 200805
                               auto count = std::distance(part.begin(), part.end());
                               auto base = part.begin();
                               pfor_nowait(int index  = 0; index < count; index++) {
                                   auto it = base + index;
                       #else
                               pfor_nowait(auto it = part.begin(); it < part.end(); it++) {
                       #endif
                       )cpp";
                out << "try{\n";
                out << "for(const auto& env0 : *it) {\n";

                visit_(type_identity<TupleOperation>(), piscan, out);

                out << "}\n";
                out << "} catch(std::exception &e) { signalHandler->error(e.what());}\n";
                out << "}\n";
            }

            PRINT_END_COMMENT(out);
        }

        void visit_(
                type_identity<IndexIfExists>, const IndexIfExists& iifexists, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            const auto* rel = synthesiser.lookup(iifexists.getRelation());
            auto relName = synthesiser.getRelationName(rel);
            auto identifier = iifexists.getTupleId();
            const auto& rangePatternLower = iifexists.getRangePattern().first;
            const auto& rangePatternUpper = iifexists.getRangePattern().second;
            auto keys = isa->getSearchSignature(&iifexists);

            // check list of keys
            assert(0 < rel->getArity() && "AstToRamTranslator failed");
            auto ctxName = "READ_OP_CONTEXT(" + synthesiser.getOpContextName(*rel) + ")";
            auto rangeBounds = getPaddedRangeBounds(*rel, rangePatternLower, rangePatternUpper);

            out << "auto range = " << relName << "->"
                << "lowerUpperRange_" << keys << "(" << rangeBounds.first.str() << ","
                << rangeBounds.second.str() << "," << ctxName << ");\n";
            out << "for(const auto& env" << identifier << " : range) {\n";
            out << "if( ";

            dispatch(iifexists.getCondition(), out);

            out << ") {\n";

            visit_(type_identity<TupleOperation>(), iifexists, out);

            out << "break;\n";
            out << "}\n";
            out << "}\n";

            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<ParallelIndexIfExists>, const ParallelIndexIfExists& piifexists,
                std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            const auto* rel = synthesiser.lookup(piifexists.getRelation());
            auto relName = synthesiser.getRelationName(rel);
            const auto& rangePatternLower = piifexists.getRangePattern().first;
            const auto& rangePatternUpper = piifexists.getRangePattern().second;
            auto keys = isa->getSearchSignature(&piifexists);

            assert(piifexists.getTupleId() == 0 && "not outer-most loop");
            assert(0 < rel->getArity() && "AstToRamTranslator failed");
            assert(!preambleIssued && "only first loop can be made parallel");
            preambleIssued = true;

            PRINT_BEGIN_COMMENT(out);
            auto rangeBounds = getPaddedRangeBounds(*rel, rangePatternLower, rangePatternUpper);
            out << "auto range = " << relName
                << "->"
                // TODO (b-scholz): context may be missing here?
                << "lowerUpperRange_" << keys << "(" << rangeBounds.first.str() << ","
                << rangeBounds.second.str() << ");\n";
            out << "auto part = range.partition();\n";
            out << "PARALLEL_START_IF(souffle::parallelWorthIt(part))\n";
            out << preamble.str();
            out << R"cpp(
                   #if defined _OPENMP && _OPENMP < 200805
                           auto count = std::distance(part.begin(), part.end());
                           auto base = part.begin();
                           pfor_nowait(int index  = 0; index < count; index++) {
                               auto it = base + index;
                   #else
                           pfor_nowait(auto it = part.begin(); it < part.end(); it++) {
                   #endif
                   )cpp";
            out << "try{";
            out << "for(const auto& env0 : *it) {\n";
            out << "if( ";

            dispatch(piifexists.getCondition(), out);

            out << ") {\n";

            visit_(type_identity<TupleOperation>(), piifexists, out);

            out << "break;\n";
            out << "}\n";
            out << "}\n";
            out << "} catch(std::exception &e) { signalHandler->error(e.what());}\n";
            out << "}\n";

            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<UnpackRecord>, const UnpackRecord& unpack, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            auto arity = unpack.getArity();

            synthesiser.arities.emplace(arity);

            // look up reference
            out << "RamDomain const ref = ";
            dispatch(unpack.getExpression(), out);
            out << ";\n";

            // Handle nil case.
            out << "if (ref == 0) continue;\n";

            // Unpack tuple
            out << "const RamDomain *"
                << "env" << unpack.getTupleId() << " = "
                << "recordTable.unpack(ref," << arity << ");"
                << "\n";

            out << "{\n";

            // continue with condition checks and nested body
            visit_(type_identity<TupleOperation>(), unpack, out);

            out << "}\n";
            PRINT_END_COMMENT(out);
        }

        std::string initValue(const Aggregator& aggregator) {
            if (const auto* ia = as<ram::IntrinsicAggregator>(aggregator)) {
                switch (ia->getFunction()) {
                    case AggregateOp::MIN: return "MAX_RAM_SIGNED";
                    case AggregateOp::FMIN: return "MAX_RAM_FLOAT";
                    case AggregateOp::UMIN: return "MAX_RAM_UNSIGNED";
                    case AggregateOp::MAX: return "MIN_RAM_SIGNED";
                    case AggregateOp::FMAX: return "MIN_RAM_FLOAT";
                    case AggregateOp::UMAX: return "MIN_RAM_UNSIGNED";
                    case AggregateOp::COUNT:
                    case AggregateOp::MEAN:
                    case AggregateOp::FSUM:
                    case AggregateOp::USUM:
                    case AggregateOp::SUM: return "0";
                }
            } else if (const auto* uda = as<ram::UserDefinedAggregator>(aggregator)) {
                assert(uda);
                std::stringstream ss;
                dispatch(*uda->getInitValue(), ss);
                return ss.str();
            }
            fatal("Unhandled aggregate operation");
        }

        void updateRes(std::ostream& out, const AbstractAggregate& aggregate) {
            const auto& aggregator = aggregate.getAggregator();
            if (const auto* ia = as<ram::IntrinsicAggregator>(aggregator)) {
                AggregateOp aggregateFun = ia->getFunction();
                std::string type = getType(aggregator);
                switch (aggregateFun) {
                    case AggregateOp::FMIN:
                    case AggregateOp::UMIN:
                    case AggregateOp::MIN:
                        out << "res0 = std::min(res0,ramBitCast<" << type << ">(";
                        dispatch(aggregate.getExpression(), out);
                        out << "));\n";
                        break;
                    case AggregateOp::FMAX:
                    case AggregateOp::UMAX:
                    case AggregateOp::MAX:
                        out << "res0 = std::max(res0,ramBitCast<" << type << ">(";
                        dispatch(aggregate.getExpression(), out);
                        out << "));\n";
                        break;
                    case AggregateOp::COUNT: out << "++res0\n;"; break;
                    case AggregateOp::FSUM:
                    case AggregateOp::USUM:
                    case AggregateOp::SUM:
                        out << "res0 += "
                            << "ramBitCast<" << type << ">(";
                        dispatch(aggregate.getExpression(), out);
                        out << ");\n";
                        break;

                    case AggregateOp::MEAN:
                        out << "res0 += "
                            << "ramBitCast<RamFloat>(";
                        dispatch(aggregate.getExpression(), out);
                        out << ");\n";
                        out << "++res1;\n";
                        break;
                }
            } else if (const auto* uda = as<ram::UserDefinedAggregator>(aggregator)) {
                out << "res0 = " << uda->getName() << "(";
                if (uda->isStateful()) {
                    out << "&symTable, &recordTable, ";
                }
                out << "res0, ";
                dispatch(aggregate.getExpression(), out);
                out << ");\n";
            }
        }

        bool shouldRunNested(const Aggregator& aggregator) {
            if (const auto* ia = as<ram::IntrinsicAggregator>(aggregator)) {
                switch (ia->getFunction()) {
                    case AggregateOp::COUNT:
                    case AggregateOp::FSUM:
                    case AggregateOp::USUM:
                    case AggregateOp::SUM: return true;
                    default: return false;
                }
            } else if (isA<ram::UserDefinedAggregator>(aggregator)) {
                return true;
            }
            fatal("Unhandled aggregate operation");
        }

        std::string getType(const Aggregator& aggregator) {
            auto str = [&](souffle::TypeAttribute ta) {
                switch (ta) {
                    case TypeAttribute::Signed: return "RamSigned";
                    case TypeAttribute::Unsigned: return "RamUnsigned";
                    case TypeAttribute::Float: return "RamFloat";
                    case TypeAttribute::Symbol:
                    case TypeAttribute::ADT:
                    case TypeAttribute::Record: return "RamDomain";
                    default: return "RamDomain";
                }
            };
            if (const auto* ia = as<ram::IntrinsicAggregator>(aggregator)) {
                return str(getTypeAttributeAggregate(ia->getFunction()));
            } else if (const auto* uda = as<ram::UserDefinedAggregator>(aggregator)) {
                return str(uda->getReturnType());
            }
            fatal("Unhandled aggregator");
        }

        std::tuple<std::string, std::string, int> reductionOperation(const Aggregator& aggregator) {
            if (const auto* ia = as<ram::IntrinsicAggregator>(aggregator)) {
                switch (ia->getFunction()) {
                    case AggregateOp::MIN:
                    case AggregateOp::FMIN:
                    case AggregateOp::UMIN: return std::make_tuple("min", "", 200805);
                    case AggregateOp::MAX:
                    case AggregateOp::FMAX:
                    case AggregateOp::UMAX: return std::make_tuple("max", "", 200805);
                    case AggregateOp::MEAN:
                    case AggregateOp::FSUM:
                    case AggregateOp::USUM:
                    case AggregateOp::COUNT:
                    case AggregateOp::SUM: return std::make_tuple("+", "", 0);
                    default: fatal("Unhandled aggregate operation");
                }
            } else if (const auto* uda = as<ram::UserDefinedAggregator>(aggregator)) {
                std::stringstream def;
                std::string name = uda->getName();
                def << "#pragma omp declare reduction("
                    << "reduction_" << name << " : " << getType(aggregator) << " : \\\n";
                // TODO: does not work for stateful functors
                def << "omp_out = " << name << "(omp_out, omp_in) )\\\n";
                def << "initializer (omp_priv=(omp_orig))\n";
                return std::make_tuple("reduction_" + name, def.str(), 0);
            }
            fatal("Unhandled aggregator");
        }

        void ifIntrinsic(const ram::Aggregator& aggregator, AggregateOp op, std::function<void()> fn) {
            if (const auto* ia = as<ram::IntrinsicAggregator>(aggregator)) {
                if (ia->getFunction() == op) {
                    fn();
                };
            }
        }

        void visit_(type_identity<ParallelIndexAggregate>, const ParallelIndexAggregate& aggregate,
                std::ostream& out) override {
            assert(aggregate.getTupleId() == 0 && "not outer-most loop");
            assert(!preambleIssued && "only first loop can be made parallel");
            preambleIssued = true;
            PRINT_BEGIN_COMMENT(out);
            // get some properties
            const auto* rel = synthesiser.lookup(aggregate.getRelation());
            auto arity = rel->getArity();
            auto relName = synthesiser.getRelationName(rel);
            auto ctxName = "READ_OP_CONTEXT(" + synthesiser.getOpContextName(*rel) + ")";
            auto identifier = aggregate.getTupleId();

            // aggregate tuple storing the result of aggregate
            std::string tuple_type = "Tuple<RamDomain," + toString(arity) + ">";

            // declare environment variable
            out << "Tuple<RamDomain,1> env" << identifier << ";\n";

            // get range to aggregate
            auto keys = isa->getSearchSignature(&aggregate);

            const ram::Aggregator& aggregator = aggregate.getAggregator();

            bool isCount = false;
            ifIntrinsic(aggregator, AggregateOp::COUNT, [&]() { isCount = true; });

            // special case: counting number elements over an unrestricted predicate
            if (isCount && keys.empty() && isTrue(&aggregate.getCondition())) {
                // shortcut: use relation size
                out << "env" << identifier << "[0] = " << relSizeExpr(relName) << ";\n";
                out << "{\n";  // to match PARALLEL_END closing bracket
                out << preamble.str();
                visit_(type_identity<TupleOperation>(), aggregate, out);
                PRINT_END_COMMENT(out);
                return;
            }

            // init result and reduction operation
            std::string init = initValue(aggregator);
            out << "bool shouldRunNested = " << (shouldRunNested(aggregator) ? "true" : "false") << ";\n";

            // Set reduction operation
            std::string op;
            std::string op_def;
            int omp_min_ver;
            std::tie(op, op_def, omp_min_ver) = reductionOperation(aggregator);

            // res0 stores the aggregate result
            std::string sharedVariable = "res0";

            std::string type = getType(aggregator);

            out << type << " res0 = " << init << ";\n";
            ifIntrinsic(aggregator, AggregateOp::MEAN, [&]() {
                out << "RamUnsigned res1 = 0;\n";
                sharedVariable += ", res1";
            });

            out << preamble.str();
            out << "PARALLEL_START\n";
            // check whether there is an index to use
            if (keys.empty()) {
                // OMP reduction is not available on all versions of OpenMP
                out << "#if defined _OPENMP && _OPENMP >= " << omp_min_ver << "\n";
                out << op_def << "\n";
                out << "#pragma omp for reduction(" << op << ":" << sharedVariable << ")\n";
                out << "#endif\n";

                out << "for(const auto& env" << identifier << " : "
                    << "*" << relName << ") {\n";
            } else {
                const auto& rangePatternLower = aggregate.getRangePattern().first;
                const auto& rangePatternUpper = aggregate.getRangePattern().second;

                auto rangeBounds = getPaddedRangeBounds(*rel, rangePatternLower, rangePatternUpper);
                out << "auto range = " << relName << "->"
                    << "lowerUpperRange_" << keys << "(" << rangeBounds.first.str() << ","
                    << rangeBounds.second.str() << "," << ctxName << ");\n";

                out << "auto part = range.partition();\n";

                // old OpenMP versions cannot loop on iterators
                out << R"cpp(
                   #if defined _OPENMP && _OPENMP < 200805
                           auto count = std::distance(part.begin(), part.end());
                           auto base = part.begin();
                   #endif
                   )cpp";

                // OMP reduction is not available on all versions of OpenMP
                out << "#if defined _OPENMP && _OPENMP >= " << omp_min_ver << "\n";
                out << op_def << "\n";
                out << "#pragma omp for reduction(" << op << ":" << sharedVariable << ")\n";
                out << "#endif\n";

                // iterate over each part
                out << R"cpp(
                   #if defined _OPENMP && _OPENMP < 200805
                           for(int index  = 0; index < count; index++) {
                               auto it = base + index;
                   #else
                           for(auto it = part.begin(); it < part.end(); ++it) {
                   #endif
                   )cpp";
                // iterate over tuples in each part
                out << "for (const auto& env" << identifier << ": *it) {\n";
            }

            // produce condition inside the loop if necessary
            out << "if( ";
            dispatch(aggregate.getCondition(), out);
            out << ") {\n";

            out << "shouldRunNested = true;\n";

            // pick function
            updateRes(out, aggregate);

            // end if statement
            out << "}\n";

            // end aggregator loop
            out << "}\n";

            // if keys weren't empty then there'll be another loop to close off
            if (!keys.empty()) {
                out << "}\n";
            }

            // start single-threaded section
            out << "#pragma omp single\n{\n";

            ifIntrinsic(aggregator, AggregateOp::MEAN, [&]() {
                out << "if (res1 != 0) {\n";
                out << "res0 = res0 / res1;\n";
                out << "}\n";
            });

            // write result into environment tuple
            out << "env" << identifier << "[0] = ramBitCast(res0);\n";

            // check whether there exists a min/max first before next loop
            out << "if (shouldRunNested) {\n";
            visit_(type_identity<TupleOperation>(), aggregate, out);
            out << "}\n";
            // end single-threaded section
            out << "}\n";
            PRINT_END_COMMENT(out);
        }

        bool isGuaranteedToBeMinimum(const IndexAggregate& aggregate) {
            auto identifier = aggregate.getTupleId();
            auto keys = isa->getSearchSignature(&aggregate);
            RelationRepresentation repr = synthesiser.lookup(aggregate.getRelation())->getRepresentation();

            const auto* tupleElem = as<TupleElement>(aggregate.getExpression());
            return tupleElem && tupleElem->getTupleId() == identifier &&
                   keys[tupleElem->getElement()] != ram::analysis::AttributeConstraint::None &&
                   (repr == RelationRepresentation::BTREE || repr == RelationRepresentation::DEFAULT);
        }

        void visit_(
                type_identity<IndexAggregate>, const IndexAggregate& aggregate, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            // get some properties
            const auto* rel = synthesiser.lookup(aggregate.getRelation());
            auto arity = rel->getArity();
            auto relName = synthesiser.getRelationName(rel);
            auto ctxName = "READ_OP_CONTEXT(" + synthesiser.getOpContextName(*rel) + ")";
            auto identifier = aggregate.getTupleId();

            // aggregate tuple storing the result of aggregate
            std::string tuple_type = "Tuple<RamDomain," + toString(arity) + ">";

            // declare environment variable
            out << "Tuple<RamDomain,1> env" << identifier << ";\n";

            // get range to aggregate
            auto keys = isa->getSearchSignature(&aggregate);

            const ram::Aggregator& aggregator = aggregate.getAggregator();

            bool isCount = false;
            ifIntrinsic(aggregator, AggregateOp::COUNT, [&]() { isCount = true; });

            // special case: counting number elements over an unrestricted predicate
            if (isCount && keys.empty() && isTrue(&aggregate.getCondition())) {
                // shortcut: use relation size
                out << "env" << identifier << "[0] = " << relSizeExpr(relName) << ";\n";
                visit_(type_identity<TupleOperation>(), aggregate, out);
                PRINT_END_COMMENT(out);
                return;
            }

            // init result
            std::string init = initValue(aggregator);
            out << "bool shouldRunNested = " << (shouldRunNested(aggregator) ? "true" : "false") << ";\n";

            std::string type = getType(aggregator);

            out << type << " res0 = " << init << ";\n";

            ifIntrinsic(aggregator, AggregateOp::MEAN, [&]() { out << "RamUnsigned res1 = 0;\n"; });

            // check whether there is an index to use
            if (keys.empty()) {
                out << "for(const auto& env" << identifier << " : "
                    << "*" << relName << ") {\n";
            } else {
                const auto& rangePatternLower = aggregate.getRangePattern().first;
                const auto& rangePatternUpper = aggregate.getRangePattern().second;

                auto rangeBounds = getPaddedRangeBounds(*rel, rangePatternLower, rangePatternUpper);

                out << "auto range = " << relName << "->"
                    << "lowerUpperRange_" << keys << "(" << rangeBounds.first.str() << ","
                    << rangeBounds.second.str() << "," << ctxName << ");\n";

                // aggregate result
                out << "for(const auto& env" << identifier << " : range) {\n";
            }

            // produce condition inside the loop
            out << "if( ";
            dispatch(aggregate.getCondition(), out);
            out << ") {\n";

            out << "shouldRunNested = true;\n";

            // pick function
            updateRes(out, aggregate);
            auto printBreak = [&]() {
                if (isGuaranteedToBeMinimum(aggregate)) {
                    out << "break;\n";
                }
            };
            ifIntrinsic(aggregator, AggregateOp::FMIN, printBreak);
            ifIntrinsic(aggregator, AggregateOp::UMIN, printBreak);
            ifIntrinsic(aggregator, AggregateOp::MIN, printBreak);

            out << "}\n";

            // end aggregator loop
            out << "}\n";

            ifIntrinsic(aggregator, AggregateOp::MEAN, [&]() {
                out << "if (res1 != 0) {\n";
                out << "res0 = res0 / res1;\n";
                out << "}\n";
            });

            // write result into environment tuple
            out << "env" << identifier << "[0] = ramBitCast(res0);\n";

            // check whether there exists a min/max first before next loop
            out << "if (shouldRunNested) {\n";
            visit_(type_identity<TupleOperation>(), aggregate, out);
            out << "}\n";

            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<ParallelAggregate>, const ParallelAggregate& aggregate,
                std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            // get some properties
            const auto* rel = synthesiser.lookup(aggregate.getRelation());
            auto relName = synthesiser.getRelationName(rel);
            auto ctxName = "READ_OP_CONTEXT(" + synthesiser.getOpContextName(*rel) + ")";
            auto identifier = aggregate.getTupleId();

            assert(aggregate.getTupleId() == 0 && "not outer-most loop");
            assert(!preambleIssued && "only first loop can be made parallel");
            preambleIssued = true;

            // declare environment variable
            out << "Tuple<RamDomain,1> env" << identifier << ";\n";

            const ram::Aggregator& aggregator = aggregate.getAggregator();

            bool isCount = false;
            ifIntrinsic(aggregator, AggregateOp::COUNT, [&]() { isCount = true; });

            // special case: counting number elements over an unrestricted predicate
            if (isCount && isTrue(&aggregate.getCondition())) {
                // shortcut: use relation size
                out << "env" << identifier << "[0] = " << relSizeExpr(relName) << ";\n";
                out << "PARALLEL_START\n";
                out << preamble.str();
                visit_(type_identity<TupleOperation>(), aggregate, out);
                PRINT_END_COMMENT(out);
                return;
            }

            // init result
            std::string init = initValue(aggregator);
            out << "bool shouldRunNested = " << (shouldRunNested(aggregator) ? "true" : "false") << ";\n";

            // Set reduction operation
            std::string op;
            std::string op_def;
            int omp_min_ver;
            std::tie(op, op_def, omp_min_ver) = reductionOperation(aggregator);

            std::string type = getType(aggregator);

            out << type << " res0 = " << init << ";\n";

            std::string sharedVariable = "res0";
            ifIntrinsic(aggregator, AggregateOp::MEAN, [&]() {
                out << "RamUnsigned res1 = " << init << ";\n";
                sharedVariable += ", res1";
            });

            // create a partitioning of the relation to iterate over simeltaneously
            out << "auto part = " << relName << "->partition();\n";
            out << "PARALLEL_START_IF(souffle::parallelWorthIt(part))\n";
            out << preamble.str();

            // old OpenMP versions cannot loop on iterators
            out << R"cpp(
                   #if defined _OPENMP && _OPENMP < 200805
                           auto count = std::distance(part.begin(), part.end());
                           auto base = part.begin();
                   #endif
                   )cpp";

            // pragma statement
            out << "#if defined _OPENMP && _OPENMP >= " << omp_min_ver << "\n";
            out << op_def << "\n";
            out << "#pragma omp for reduction(" << op << ":" << sharedVariable << ")\n";
            out << "#endif\n";

            // iterate over each part
            out << R"cpp(
                   #if defined _OPENMP && _OPENMP < 200805
                           for(int index  = 0; index < count; index++) {
                               auto it = base + index;
                   #else
                           for(auto it = part.begin(); it < part.end(); ++it) {
                   #endif
                   )cpp";
            // iterate over tuples in each part
            out << "for (const auto& env" << identifier << ": *it) {\n";

            // produce condition inside the loop
            out << "if( ";
            dispatch(aggregate.getCondition(), out);
            out << ") {\n";

            out << "shouldRunNested = true;\n";
            // pick function
            updateRes(out, aggregate);

            out << "}\n";

            // end aggregator loop
            out << "}\n";
            // end partition loop
            out << "}\n";

            // the rest shouldn't be run in parallel
            out << "#pragma omp single\n{\n";

            ifIntrinsic(aggregator, AggregateOp::MEAN, [&]() {
                out << "if (res1 != 0) {\n";
                out << "res0 = res0 / res1;\n";
                out << "}\n";
            });

            // write result into environment tuple
            out << "env" << identifier << "[0] = ramBitCast(res0);\n";

            // check whether there exists a min/max first before next loop
            out << "if (shouldRunNested) {\n";
            visit_(type_identity<TupleOperation>(), aggregate, out);
            out << "}\n";
            out << "}\n";  // to close off pragma omp single section
            PRINT_END_COMMENT(out);
        }
        void visit_(type_identity<Aggregate>, const Aggregate& aggregate, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            // get some properties
            const auto* rel = synthesiser.lookup(aggregate.getRelation());
            auto relName = synthesiser.getRelationName(rel);
            auto ctxName = "READ_OP_CONTEXT(" + synthesiser.getOpContextName(*rel) + ")";
            auto identifier = aggregate.getTupleId();

            // declare environment variable
            out << "Tuple<RamDomain,1> env" << identifier << ";\n";

            const ram::Aggregator& aggregator = aggregate.getAggregator();

            bool isCount = false;
            ifIntrinsic(aggregator, AggregateOp::COUNT, [&]() { isCount = true; });

            // special case: counting number elements over an unrestricted predicate
            if (isCount && isTrue(&aggregate.getCondition())) {
                // shortcut: use relation size
                out << "env" << identifier << "[0] = " << relSizeExpr(relName) << ";\n";
                visit_(type_identity<TupleOperation>(), aggregate, out);
                PRINT_END_COMMENT(out);
                return;
            }

            // init result
            std::string init = initValue(aggregator);
            out << "bool shouldRunNested = " << (shouldRunNested(aggregator) ? "true" : "false") << ";\n";

            std::string type = getType(aggregator);

            out << type << " res0 = " << init << ";\n";

            ifIntrinsic(aggregator, AggregateOp::MEAN, [&]() { out << "RamUnsigned res1 = 0;\n"; });

            // check whether there is an index to use
            out << "for(const auto& env" << identifier << " : "
                << "*" << relName << ") {\n";

            // produce condition inside the loop
            out << "if( ";
            dispatch(aggregate.getCondition(), out);
            out << ") {\n";

            out << "shouldRunNested = true;\n";
            // pick function
            updateRes(out, aggregate);

            out << "}\n";

            // end aggregator loop
            out << "}\n";

            ifIntrinsic(aggregator, AggregateOp::MEAN, [&]() { out << "res0 = res0 / res1;\n"; });

            // write result into environment tuple
            out << "env" << identifier << "[0] = ramBitCast(res0);\n";

            // check whether there exists a min/max first before next loop
            out << "if (shouldRunNested) {\n";
            visit_(type_identity<TupleOperation>(), aggregate, out);
            out << "}\n";

            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<Filter>, const Filter& filter, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            if (auto hc = headChecks.find(&filter); hc != headChecks.end()) {
                // head check NOT R(t) done by the insert buffer (souffle/datastructure/HeadCheck.h)
                const auto* ins = as<Insert>(&filter.getOperation());
                const auto* rel = synthesiser.lookup(hc->second->getRelation());
                const auto* target = synthesiser.lookup(ins->getRelation());
                std::vector<const Condition*> conds;
                flattenConjunction(filter.getCondition(), conds);
                // conjuncts before the head check guard the push; the ones after it go to the
                // buffer as a predicate, evaluated after an immediate check (original order) or
                // before a deferred one
                std::size_t at = 0;
                while (at < conds.size()) {
                    const auto* neg = as<Negation>(conds[at]);
                    if (neg != nullptr && &neg->getOperand() == hc->second) {
                        break;
                    }
                    at++;
                }
                auto emitConds = [&](std::size_t from, std::size_t to) {
                    if (from == to) {
                        out << "true";
                        return;
                    }
                    for (std::size_t k = from; k < to; k++) {
                        out << (k == from ? "(" : " && (");
                        dispatch(*conds[k], out);
                        out << ")";
                    }
                };
                out << "if( ";
                emitConds(0, at);
                out << ") {\n";
                out << "Tuple<RamDomain," << target->getArity() << "> tuple{{" << join(ins->getValues(), ",", rec)
                    << "}};\n";
                out << "static souffle::hck::Site hckSite;\n";
                if (auto hb = headBatchIds.find(&filter); hb != headBatchIds.end()) {
                    // the batch of this site, declared with the thread's operation contexts (headBatches)
                    const auto xs = headBatchExtras(conds, at);
                    out << "if (" << bufferedInserts.at(ins) << ".batchable(hckSite)) hb_" << hb->second
                        << ".add(tuple, std::array<RamDomain," << xs.size() << ">{{";
                    for (std::size_t j = 0; j < xs.size(); j++) {
                        out << (j == 0 ? "" : ",") << "env" << xs[j].first << "[" << xs[j].second << "]";
                    }
                    out << "}});\nelse ";
                }
                out << bufferedInserts.at(ins) << ".pushHead(tuple, *" << synthesiser.getRelationName(rel)
                    << ", READ_OP_CONTEXT(" << synthesiser.getOpContextName(*rel) << "), hckSite, [&]() -> bool { return ";
                emitConds(at + 1, conds.size());
                out << "; });\n";
                out << "}\n";
                PRINT_END_COMMENT(out);
                return;
            }
            out << "if( ";
            dispatch(filter.getCondition(), out);
            out << ") {\n";
            visit_(type_identity<NestedOperation>(), filter, out);
            out << "}\n";
            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<Break>, const Break& breakOp, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            out << "if( ";
            dispatch(breakOp.getCondition(), out);
            out << ") break;\n";
            visit_(type_identity<NestedOperation>(), breakOp, out);
            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<GuardedInsert>, const GuardedInsert& guardedInsert,
                std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            const auto* rel = synthesiser.lookup(guardedInsert.getRelation());
            auto arity = rel->getArity();
            auto relName = synthesiser.getRelationName(rel);
            auto ctxName = "READ_OP_CONTEXT(" + synthesiser.getOpContextName(*rel) + ")";

            auto condition = guardedInsert.getCondition();
            // guarded conditions
            out << "if( ";
            dispatch(*condition, out);
            out << ") {\n";

            // create inserted tuple
            out << "Tuple<RamDomain," << arity << "> tuple{{" << join(guardedInsert.getValues(), ",", rec)
                << "}};\n";

            if (guardedInsert.isClaim()) {
                // claim form: insert only if this insert is the first to add the key to the key
                // set of the relation (atomic, so the query may run in parallel)
                const auto& keys = guardedInsert.getClaimKeys();
                out << "if (" << synthesiser.choiceKeySetName(guardedInsert.getClaimSet()) << ".insert(Tuple<RamDomain,"
                    << keys.size() << ">{{"
                    << join(keys, ",", [](auto& os, std::size_t k) { os << "tuple[" << k << "]"; })
                    << "}})) {\n";
            }

            // insert tuple (into this thread's insert buffer if the loop buffers the relation)
            if (auto it = bufferedInserts.find(&guardedInsert); it != bufferedInserts.end()) {
                out << it->second << ".push(tuple);\n";
            } else {
                out << relName << "->"
                    << "insert(tuple," << ctxName << ");\n";
            }

            if (guardedInsert.isClaim()) {
                out << "}\n";
            }

            // end of conseq body.
            out << "}\n";

            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<Insert>, const Insert& insert, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            const auto* rel = synthesiser.lookup(insert.getRelation());
            auto arity = rel->getArity();
            auto relName = synthesiser.getRelationName(rel);
            auto ctxName = "READ_OP_CONTEXT(" + synthesiser.getOpContextName(*rel) + ")";

            // create inserted tuple
            out << "Tuple<RamDomain," << arity << "> tuple{{" << join(insert.getValues(), ",", rec)
                << "}};\n";

            // insert tuple (into this thread's insert buffer if the loop buffers the relation)
            if (auto it = bufferedInserts.find(&insert); it != bufferedInserts.end()) {
                out << it->second << ".push(tuple);\n";
            } else {
                out << relName << "->"
                    << "insert(tuple," << ctxName << ");\n";
            }

            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<Erase>, const Erase& erase, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            const auto* rel = synthesiser.lookup(erase.getRelation());
            auto arity = rel->getArity();
            auto relName = synthesiser.getRelationName(rel);
            // create inserted tuple
            out << "Tuple<RamDomain," << arity << "> tuple{{" << join(erase.getValues(), ",", rec) << "}};\n";

            // insert tuple
            out << relName << "->erase(tuple);\n";
            PRINT_END_COMMENT(out);
        }

        // -- conditions --

        void visit_(type_identity<True>, const True&, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            out << "true";
            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<False>, const False&, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            out << "false";
            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<Conjunction>, const Conjunction& conj, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            dispatch(conj.getLHS(), out);
            out << " && ";
            dispatch(conj.getRHS(), out);
            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<Negation>, const Negation& neg, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            out << "!(";
            dispatch(neg.getOperand(), out);
            out << ")";
            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<Constraint>, const Constraint& rel, std::ostream& out) override {
            if (rel.getOperator() == BinaryConstraintOp::LT && isA<RelationSize>(rel.getLHS()) &&
                    isA<RelationSize>(rel.getRHS())) {
                const auto& l = as<RelationSize>(rel.getLHS())->getRelation();
                const auto& r = as<RelationSize>(rel.getRHS())->getRelation();
                out << "souffle::sizeLessThan(*" << synthesiser.getRelationName(synthesiser.lookup(l))
                    << ", *" << synthesiser.getRelationName(synthesiser.lookup(r)) << ")";
                return;
            }
            if (rel.getOperator() == BinaryConstraintOp::ULE && isA<RelationSize>(rel.getLHS()) &&
                    isA<UnsignedConstant>(rel.getRHS())) {
                const auto& l = as<RelationSize>(rel.getLHS())->getRelation();
                out << "souffle::sizeAtMost(*" << synthesiser.getRelationName(synthesiser.lookup(l))
                    << ", " << as<UnsignedConstant>(rel.getRHS())->getValue() << "ULL)";
                return;
            }
            // clang-format off
#define EVAL_CHILD(ty, idx)        \
    out << "ramBitCast<" #ty ">("; \
    dispatch(rel.idx(), out);      \
    out << ")"
#define COMPARE_NUMERIC(ty, op) \
    out << "(";                 \
    EVAL_CHILD(ty, getLHS);     \
    out << " " #op " ";         \
    EVAL_CHILD(ty, getRHS);     \
    out << ")";                 \
    break
#define COMPARE_STRING(op)                \
    out << "(symTable.decode(";           \
    EVAL_CHILD(RamDomain, getLHS);        \
    out << ") " #op " symTable.decode(";  \
    EVAL_CHILD(RamDomain, getRHS);        \
    out << "))";                          \
    break
#define COMPARE_EQ_NE(opCode, op)                                         \
    case BinaryConstraintOp::   opCode: COMPARE_NUMERIC(RamDomain  , op); \
    case BinaryConstraintOp::F##opCode: COMPARE_NUMERIC(RamFloat   , op);
#define COMPARE(opCode, op)                                               \
    case BinaryConstraintOp::   opCode: COMPARE_NUMERIC(RamSigned  , op); \
    case BinaryConstraintOp::U##opCode: COMPARE_NUMERIC(RamUnsigned, op); \
    case BinaryConstraintOp::F##opCode: COMPARE_NUMERIC(RamFloat   , op); \
    case BinaryConstraintOp::S##opCode: COMPARE_STRING(op);
            // clang-format on

            PRINT_BEGIN_COMMENT(out);
            switch (rel.getOperator()) {
                // comparison operators
                COMPARE_EQ_NE(EQ, ==)
                COMPARE_EQ_NE(NE, !=)

                COMPARE(LT, <)
                COMPARE(LE, <=)
                COMPARE(GT, >)
                COMPARE(GE, >=)

                // strings
                case BinaryConstraintOp::MATCH: {
                    if (const StringConstant* str = as<StringConstant>(&rel.getLHS()); str) {
                        const auto& regex = synthesiser.compileRegex(str->getConstant());
                        if (regex) {
                            out << "std::regex_match(symTable.decode(";
                            dispatch(rel.getRHS(), out);
                            out << "), regexes.at(" << *regex << "))";
                        } else {
                            out << "false";
                        }
                    } else {
                        synthesiser.SubroutineUsingStdRegex = true;
                        out << "regex_wrapper(symTable.decode(";
                        dispatch(rel.getLHS(), out);
                        out << "),symTable.decode(";
                        dispatch(rel.getRHS(), out);
                        out << "))";
                    }
                    break;
                }
                case BinaryConstraintOp::NOT_MATCH: {
                    if (const StringConstant* str = as<StringConstant>(&rel.getLHS()); str) {
                        const auto& regex = synthesiser.compileRegex(str->getConstant());
                        if (regex) {
                            out << "!std::regex_match(symTable.decode(";
                            dispatch(rel.getRHS(), out);
                            out << "), regexes.at(" << *regex << "))";
                        } else {
                            out << "false";
                        }
                    } else {
                        synthesiser.SubroutineUsingStdRegex = true;
                        out << "!regex_wrapper(symTable.decode(";
                        dispatch(rel.getLHS(), out);
                        out << "),symTable.decode(";
                        dispatch(rel.getRHS(), out);
                        out << "))";
                    }
                    break;
                }
                case BinaryConstraintOp::CONTAINS: {
                    out << "(symTable.decode(";
                    dispatch(rel.getRHS(), out);
                    out << ").find(symTable.decode(";
                    dispatch(rel.getLHS(), out);
                    out << ")) != std::string::npos)";
                    break;
                }
                case BinaryConstraintOp::NOT_CONTAINS: {
                    out << "(symTable.decode(";
                    dispatch(rel.getRHS(), out);
                    out << ").find(symTable.decode(";
                    dispatch(rel.getLHS(), out);
                    out << ")) == std::string::npos)";
                    break;
                }
            }

            PRINT_END_COMMENT(out);

#undef EVAL_CHILD
#undef COMPARE_NUMERIC
#undef COMPARE_STRING
#undef COMPARE
#undef COMPARE_EQ_NE
        }

        void visit_(
                type_identity<EmptinessCheck>, const EmptinessCheck& emptiness, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            out << synthesiser.getRelationName(synthesiser.lookup(emptiness.getRelation())) << "->"
                << "empty()";
            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<PlanChoice>, const PlanChoice& pc, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            const std::string rel = synthesiser.getRelationName(synthesiser.lookup(pc.getRelation()));
            const std::string round = planRoundVars.empty() ? "0" : planRoundVars.back();
            if (glb.config().get("autoplan") == "flip") {
                // test mode: the two plans take turns, round by round
                out << "(" << round << " % 2 == 1)";
                PRINT_END_COMMENT(out);
                return;
            }
            const std::string outer = synthesiser.getRelationName(synthesiser.lookup(pc.getOuterRelation()));
            out << "[&]() -> bool { static auto& aps = " << planSiteCode(pc) << "; return aps.deltaFirst(" << round
                << ", " << relSizeExpr(rel) << ", " << relSizeExpr(outer) << "); }()";
            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<RelationSize>, const RelationSize& size, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            out << "(RamDomain)" << relSizeExpr(synthesiser.getRelationName(synthesiser.lookup(size.getRelation())));
            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<ExistenceCheck>, const ExistenceCheck& exists, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            // get some details
            const auto* rel = synthesiser.lookup(exists.getRelation());
            auto relName = synthesiser.getRelationName(rel);
            auto ctxName = "READ_OP_CONTEXT(" + synthesiser.getOpContextName(*rel) + ")";
            auto arity = rel->getArity();
            assert(arity > 0 && "AstToRamTranslator failed");
            std::string after;
            if (glb.config().has("profile") && glb.config().has("profile-frequency") &&
                    !synthesiser.lookup(exists.getRelation())->isTemp()) {
                out << R"_((reads[)_" << synthesiser.lookupReadIdx(rel->getName()) << R"_(]++,)_";
                after = ")";
            }

            // if it is total we use the contains function
            if (isa->isTotalSignature(&exists)) {
                out << relName << "->"
                    << "contains(Tuple<RamDomain," << arity << ">{{" << join(exists.getValues(), ",", rec)
                    << "}}," << ctxName << ")" << after;
                PRINT_END_COMMENT(out);
                return;
            }

            auto rangePatternLower = exists.getValues();
            auto rangePatternUpper = exists.getValues();

            auto rangeBounds = getPaddedRangeBounds(*rel, rangePatternLower, rangePatternUpper);
            // else we conduct a range query
            out << "!" << relName << "->"
                << "lowerUpperRange";
            out << "_" << isa->getSearchSignature(&exists);
            out << "(" << rangeBounds.first.str() << "," << rangeBounds.second.str() << "," << ctxName
                << ").empty()" << after;
            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<ProvenanceExistenceCheck>, const ProvenanceExistenceCheck& provExists,
                std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            // get some details
            const auto* rel = synthesiser.lookup(provExists.getRelation());
            auto relName = synthesiser.getRelationName(rel);
            auto ctxName = "READ_OP_CONTEXT(" + synthesiser.getOpContextName(*rel) + ")";
            auto arity = rel->getArity();
            auto auxiliaryArity = rel->getAuxiliaryArity();

            // provenance not exists is never total, conduct a range query
            out << "[&]() -> bool {\n";
            out << "auto existenceCheck = " << relName << "->"
                << "lowerUpperRange";
            out << "_" << isa->getSearchSignature(&provExists);

            // parts refers to payload + rule number
            std::size_t parts = arity - auxiliaryArity + 1;

            // make a copy of provExists.getValues() so we can be sure that vals is always the same vector
            // since provExists.getValues() creates a new vector on the stack each time
            auto vals = provExists.getValues();

            // sanity check to ensure that all payload values are specified
            for (std::size_t i = 0; i < arity - auxiliaryArity; i++) {
                assert(!isUndefValue(vals[i]) &&
                        "ProvenanceExistenceCheck should always be specified for payload");
            }

            auto valsCopy = std::vector<Expression*>(vals.begin(), vals.begin() + parts);
            auto rangeBounds = getPaddedRangeBounds(*rel, valsCopy, valsCopy);

            // remove the ending }} from both strings
            rangeBounds.first.seekp(-2, std::ios_base::end);
            rangeBounds.second.seekp(-2, std::ios_base::end);

            // extra bounds for provenance height annotations
            for (std::size_t i = 0; i < auxiliaryArity - 2; i++) {
                rangeBounds.first << ",ramBitCast<RamDomain, RamSigned>(MIN_RAM_SIGNED)";
                rangeBounds.second << ",ramBitCast<RamDomain, RamSigned>(MAX_RAM_SIGNED)";
            }
            rangeBounds.first << ",ramBitCast<RamDomain, RamSigned>(MIN_RAM_SIGNED)}}";
            rangeBounds.second << ",ramBitCast<RamDomain, RamSigned>(MAX_RAM_SIGNED)}}";

            out << "(" << rangeBounds.first.str() << "," << rangeBounds.second.str() << "," << ctxName
                << ");\n";
            out << "if (existenceCheck.empty()) return false; else return ((*existenceCheck.begin())["
                << arity - auxiliaryArity + 1 << "] <= ";

            dispatch(*(provExists.getValues()[arity - auxiliaryArity + 1]), out);
            out << ")";
            out << ";}()\n";
            PRINT_END_COMMENT(out);
        }

        // -- values --
        void visit_(type_identity<UnsignedConstant>, const UnsignedConstant& constant,
                std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            out << "RamUnsigned(" << constant.getValue() << ")";
            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<FloatConstant>, const FloatConstant& constant, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            out << "RamFloat(" << constant.getValue() << ")";
            PRINT_END_COMMENT(out);
        }

        void visit_(
                type_identity<SignedConstant>, const SignedConstant& constant, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            out << "RamSigned(" << constant.getConstant() << ")";
            PRINT_END_COMMENT(out);
        }

        void visit_(
                type_identity<StringConstant>, const StringConstant& constant, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            out << "RamSigned(" << synthesiser.convertSymbol2Idx(constant.getConstant()) << ")";
            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<Variable>, const Variable& v, std::ostream& out) override {
            out << v.getName();
        }

        void visit_(type_identity<TupleElement>, const TupleElement& access, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            out << "env" << access.getTupleId() << "[" << access.getElement() << "]";
            PRINT_END_COMMENT(out);
        }

        void visit_(type_identity<AutoIncrement>, const AutoIncrement& /*inc*/, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);
            out << "(ctr++)";
            PRINT_END_COMMENT(out);
        }

        void visit_(
                type_identity<IntrinsicOperator>, const IntrinsicOperator& op, std::ostream& out) override {
#define MINMAX_SYMBOL(op)                   \
    {                                       \
        out << "symTable.encode(" #op "({"; \
        for (auto& cur : args) {            \
            out << "symTable.decode(";      \
            dispatch(*cur, out);            \
            out << "), ";                   \
        }                                   \
        out << "}))";                       \
        break;                              \
    }

            PRINT_BEGIN_COMMENT(out);

            // clang-format off
#define UNARY_OP(opcode, ty, op)                \
    case FunctorOp::opcode: {                   \
        out << "(" #op "(ramBitCast<" #ty ">("; \
        dispatch(*args[0], out);                \
        out << ")))";                           \
        break;                                  \
    }
#define UNARY_OP_I(opcode, op) UNARY_OP(   opcode, RamSigned  , op)
#define UNARY_OP_U(opcode, op) UNARY_OP(U##opcode, RamUnsigned, op)
#define UNARY_OP_F(opcode, op) UNARY_OP(F##opcode, RamFloat   , op)
#define UNARY_OP_INTEGRAL(opcode, op) \
    UNARY_OP_I(opcode, op)            \
    UNARY_OP_U(opcode, op)


#define BINARY_OP_EXPR_EX(ty, op, rhs_post)      \
    {                                            \
        out << "(ramBitCast<" #ty ">(";          \
        dispatch(*args[0], out);                 \
        out << ") " #op " ramBitCast<" #ty ">("; \
        dispatch(*args[1], out);                 \
        out << rhs_post "))";                    \
        break;                                   \
    }
#define BINARY_OP_EXPR(ty, op) BINARY_OP_EXPR_EX(ty, op, "")
#define BINARY_OP_EXPR_SHIFT(ty, op) BINARY_OP_EXPR_EX(ty, op, " & RAM_BIT_SHIFT_MASK")
#define BINARY_OP_EXPR_LOGICAL(ty, op) out << "RamDomain"; BINARY_OP_EXPR(ty, op)

#define BINARY_OP_INTEGRAL(opcode, op)                         \
    case FunctorOp::   opcode: BINARY_OP_EXPR(RamSigned  , op) \
    case FunctorOp::U##opcode: BINARY_OP_EXPR(RamUnsigned, op)
#define BINARY_OP_LOGICAL(opcode, op)                                  \
    case FunctorOp::   opcode: BINARY_OP_EXPR_LOGICAL(RamSigned  , op) \
    case FunctorOp::U##opcode: BINARY_OP_EXPR_LOGICAL(RamUnsigned, op)
#define BINARY_OP_NUMERIC(opcode, op)                          \
    BINARY_OP_INTEGRAL(opcode, op)                             \
    case FunctorOp::F##opcode: BINARY_OP_EXPR(RamFloat   , op)
#define BINARY_OP_BITWISE(opcode, op)                        \
    case FunctorOp::   opcode: /* fall through */            \
    case FunctorOp::U##opcode: BINARY_OP_EXPR(RamDomain, op)
#define BINARY_OP_INTEGRAL_SHIFT(opcode, op, tySigned, tyUnsigned)  \
    case FunctorOp::   opcode: BINARY_OP_EXPR_SHIFT(tySigned  , op) \
    case FunctorOp::U##opcode: BINARY_OP_EXPR_SHIFT(tyUnsigned, op)

#define BINARY_OP_EXP(opcode, ty, tyTemp)                                                     \
    case FunctorOp::opcode: {                                                                 \
        out << "static_cast<" #ty ">(static_cast<" #tyTemp ">(std::pow(ramBitCast<" #ty ">("; \
        dispatch(*args[0], out);                                                              \
        out << "), ramBitCast<" #ty ">(";                                                     \
        dispatch(*args[1], out);                                                              \
        out << "))))";                                                                        \
        break;                                                                                \
    }

#define NARY_OP(opcode, ty, op)            \
    case FunctorOp::opcode: {              \
        out << #op "({";                   \
        for (auto& cur : args) {           \
            out << "ramBitCast<" #ty ">("; \
            dispatch(*cur, out);           \
            out << "), ";                  \
        }                                  \
        out << "})";                       \
        break;                             \
    }
#define NARY_OP_ORDERED(opcode, op)     \
    NARY_OP(   opcode, RamSigned  , op) \
    NARY_OP(U##opcode, RamUnsigned, op) \
    NARY_OP(F##opcode, RamFloat   , op)


#define CONV_TO_STRING(opcode, ty)                \
    case FunctorOp::opcode: {                     \
        out << "symTable.encode(std::to_string("; \
        dispatch(*args[0], out);                  \
        out << "))";                              \
    } break;
#define CONV_FROM_STRING(opcode, ty)                                                       \
    case FunctorOp::opcode: {                                                              \
        synthesiser.currentClass->addInclude("\"souffle/utility/EvaluatorUtil.h\"", true); \
        out << "souffle::evaluator::symbol2numeric<" #ty ">(symTable.decode(";             \
        dispatch(*args[0], out);                                                           \
        out << "))";                                                                       \
    } break;
            // clang-format on
            if (op.getOperator() == FunctorOp::LXOR) {
                synthesiser.currentClass->addInclude("\"souffle/utility/EvaluatorUtil.h\"", true);
            }
            auto args = op.getArguments();
            switch (op.getOperator()) {
                /** Unary Functor Operators */
                case FunctorOp::ORD: {
                    dispatch(*args[0], out);
                    break;
                }
                // TODO: change the signature of `STRLEN` to return an unsigned?
                case FunctorOp::STRLEN: {
                    out << "static_cast<RamSigned>(symTable.decode(";
                    dispatch(*args[0], out);
                    out << ").size())";
                    break;
                }

                    // clang-format off
                UNARY_OP_I(NEG, -)
                UNARY_OP_F(NEG, -)

                UNARY_OP_INTEGRAL(BNOT, ~)
                UNARY_OP_INTEGRAL(LNOT, (RamDomain)!)

                /** numeric coersions follow C++ semantics. */
                // identities
                case FunctorOp::F2F:
                case FunctorOp::I2I:
                case FunctorOp::U2U:
                case FunctorOp::S2S: {
                    dispatch(*args[0], out);
                    break;
                }

                UNARY_OP(F2I, RamFloat   , static_cast<RamSigned>)
                UNARY_OP(F2U, RamFloat   , static_cast<RamUnsigned>)

                UNARY_OP(I2U, RamSigned  , static_cast<RamUnsigned>)
                UNARY_OP(I2F, RamSigned  , static_cast<RamFloat>)

                UNARY_OP(U2I, RamUnsigned, static_cast<RamSigned>)
                UNARY_OP(U2F, RamUnsigned, static_cast<RamFloat>)

                CONV_TO_STRING(F2S, RamFloat)
                CONV_TO_STRING(I2S, RamSigned)
                CONV_TO_STRING(U2S, RamUnsigned)

                CONV_FROM_STRING(S2F, RamFloat)
                CONV_FROM_STRING(S2I, RamSigned)
                CONV_FROM_STRING(S2U, RamUnsigned)

                /** Binary Functor Operators */
                // arithmetic

                BINARY_OP_NUMERIC(ADD, +)
                BINARY_OP_NUMERIC(SUB, -)
                BINARY_OP_NUMERIC(MUL, *)
                BINARY_OP_NUMERIC(DIV, /)
                BINARY_OP_INTEGRAL(MOD, %)

                BINARY_OP_EXP(FEXP, RamFloat   , RamFloat)
#if RAM_DOMAIN_SIZE == 32
                BINARY_OP_EXP(UEXP, RamUnsigned, int64_t)
                BINARY_OP_EXP( EXP, RamSigned  , int64_t)
#elif RAM_DOMAIN_SIZE == 64
                BINARY_OP_EXP(UEXP, RamUnsigned, RamUnsigned)
                BINARY_OP_EXP( EXP, RamSigned  , RamSigned)
#else
#error "unhandled domain size"
#endif

                BINARY_OP_LOGICAL(LAND, &&)
                BINARY_OP_LOGICAL(LOR , ||)
                BINARY_OP_LOGICAL(LXOR, + souffle::evaluator::lxor_infix() +)

                BINARY_OP_BITWISE(BAND, &)
                BINARY_OP_BITWISE(BOR , |)
                BINARY_OP_BITWISE(BXOR, ^)
                // Handle left-shift as unsigned to match Java semantics of `<<`, namely:
                //  "... `n << s` is `n` left-shifted `s` bit positions; ..."
                // Using `RamSigned` would imply UB due to signed overflow when shifting negatives.
                BINARY_OP_INTEGRAL_SHIFT(BSHIFT_L         , <<, RamUnsigned, RamUnsigned)
                // For right-shift, we do need sign extension.
                BINARY_OP_INTEGRAL_SHIFT(BSHIFT_R         , >>, RamSigned  , RamUnsigned)
                BINARY_OP_INTEGRAL_SHIFT(BSHIFT_R_UNSIGNED, >>, RamUnsigned, RamUnsigned)

                NARY_OP_ORDERED(MAX, std::max)
                NARY_OP_ORDERED(MIN, std::min)
                    // clang-format on

                case FunctorOp::SMAX: MINMAX_SYMBOL(std::max)

                case FunctorOp::SMIN: MINMAX_SYMBOL(std::min)

                // strings
                case FunctorOp::CAT: {
                    out << "symTable.encode(";
                    std::size_t i = 0;
                    while (i < args.size() - 1) {
                        out << "symTable.decode(";
                        dispatch(*args[i], out);
                        out << ") + ";
                        i++;
                    }
                    out << "symTable.decode(";
                    dispatch(*args[i], out);
                    out << "))";
                    break;
                }

                /** Ternary Functor Operators */
                case FunctorOp::SUBSTR: {
                    synthesiser.SubroutineUsingSubstr = true;
                    out << "symTable.encode(";
                    out << "substr_wrapper(symTable.decode(";
                    dispatch(*args[0], out);
                    out << "),(";
                    dispatch(*args[1], out);
                    out << "),(";
                    dispatch(*args[2], out);
                    out << ")))";
                    break;
                }

                case FunctorOp::RANGE:
                case FunctorOp::URANGE:
                case FunctorOp::FRANGE:
                    fatal("ICE: functor `%s` must map onto `NestedIntrinsicOperator`", op.getOperator());

                case FunctorOp::SSADD: {
                    const StringConstant* lstr = as<StringConstant>(args[0]);
                    const StringConstant* rstr = as<StringConstant>(args[1]);
                    if (lstr && rstr) {
                        out << "RamSigned("
                            << synthesiser.convertSymbol2Idx(lstr->getConstant() + rstr->getConstant())
                            << ")";
                    } else {
                        out << "symTable.encode(";
                        if (lstr) {
                            out << raw_str(lstr->getConstant());
                        } else {
                            out << "symTable.decode(";
                            dispatch(*args[0], out);
                            out << ")";
                        }
                        out << " + ";
                        if (rstr) {
                            out << raw_str(rstr->getConstant());
                        } else {
                            out << "symTable.decode(";
                            dispatch(*args[1], out);
                            out << ")";
                        }
                        out << ")";
                    }
                    break;
                }
            }
            PRINT_END_COMMENT(out);

#undef MINMAX_SYMBOL
        }

        void visit_(type_identity<NestedIntrinsicOperator>, const NestedIntrinsicOperator& op,
                std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);

            auto emitHelper = [&](auto&& func) {
                tfm::format(out, "%s(%s, [&](auto&& env%d) {\n", func,
                        join(op.getArguments(), ",", [&](auto& os, auto* arg) { return dispatch(*arg, os); }),
                        op.getTupleId());
                visit_(type_identity<TupleOperation>(), op, out);
                out << "});\n";

                PRINT_END_COMMENT(out);
            };

            auto emitRange = [&](char const* ty) {
                synthesiser.currentClass->addInclude("\"souffle/utility/EvaluatorUtil.h\"", true);
                return emitHelper(tfm::format("souffle::evaluator::runRange<%s>", ty));
            };

            switch (op.getFunction()) {
                case NestedIntrinsicOp::RANGE: return emitRange("RamSigned");
                case NestedIntrinsicOp::URANGE: return emitRange("RamUnsigned");
                case NestedIntrinsicOp::FRANGE: return emitRange("RamFloat");
            }

            UNREACHABLE_BAD_CASE_ANALYSIS
        }

        void visit_(type_identity<UserDefinedOperator>, const UserDefinedOperator& op,
                std::ostream& out) override {
            const std::string& name = op.getName();

            auto args = op.getArguments();
            if (op.isStateful()) {
                out << name << "(&symTable, &recordTable";
                for (auto& arg : args) {
                    out << ",";
                    dispatch(*arg, out);
                }
                out << ")";
            } else {
                const std::vector<TypeAttribute>& argTypes = op.getArgsTypes();

                if (op.getReturnType() == TypeAttribute::Symbol) {
                    out << "symTable.encode(";
                }
                out << name << "(";

                for (std::size_t i = 0; i < args.size(); i++) {
                    if (i > 0) {
                        out << ",";
                    }
                    switch (argTypes[i]) {
                        case TypeAttribute::Signed:
                            out << "((RamSigned)";
                            dispatch(*args[i], out);
                            out << ")";
                            break;
                        case TypeAttribute::Unsigned:
                            out << "((RamUnsigned)";
                            dispatch(*args[i], out);
                            out << ")";
                            break;
                        case TypeAttribute::Float:
                            out << "((RamFloat)";
                            dispatch(*args[i], out);
                            out << ")";
                            break;
                        case TypeAttribute::Symbol:
                            out << "symTable.decode(";
                            dispatch(*args[i], out);
                            out << ").c_str()";
                            break;
                        case TypeAttribute::ADT:
                        case TypeAttribute::Record: fatal("unhandled type");
                    }
                }
                out << ")";
                if (op.getReturnType() == TypeAttribute::Symbol) {
                    out << ")";
                }
            }
        }

        // -- records --

        void visit_(type_identity<PackRecord>, const PackRecord& pack, std::ostream& out) override {
            PRINT_BEGIN_COMMENT(out);

            const auto arity = pack.getArguments().size();

            synthesiser.arities.emplace(arity);

            out << "pack(recordTable,"
                << "Tuple<RamDomain," << arity << ">";
            if (pack.getArguments().size() == 0) {
                out << "{{}}";
            } else {
                out << "{{ramBitCast(" << join(pack.getArguments(), "),ramBitCast(", rec) << ")}}\n";
            }
            out << ")";

            PRINT_END_COMMENT(out);
        }

        // -- subroutine argument --

        void visit_(type_identity<SubroutineArgument>, const SubroutineArgument& arg,
                std::ostream& out) override {
            out << "(args)[" << arg.getArgument() << "]";
        }

        // -- subroutine return --

        void visit_(
                type_identity<SubroutineReturn>, const SubroutineReturn& ret, std::ostream& out) override {
            out << "std::lock_guard<std::mutex> guard(lock);\n";
            for (auto val : ret.getValues()) {
                if (isUndefValue(val)) {
                    out << "ret.push_back(0);\n";
                } else {
                    out << "ret.push_back(";
                    dispatch(*val, out);
                    out << ");\n";
                }
            }
        }

        // -- safety net --

        void visit_(type_identity<UndefValue>, const UndefValue&, std::ostream& /*out*/) override {
            fatal("Compilation error");
        }

        void visit_(type_identity<Node>, const Node& node, std::ostream& /*out*/) override {
            fatal("Unsupported node type: %s", typeid(node).name());
        }
    };

    out << std::setprecision(std::numeric_limits<RamFloat>::max_digits10);
    // emit code
    CodeEmitter(*this).dispatch(stmt, out);
}

std::set<std::string> Synthesiser::accessedRelations(Statement& stmt) {
    std::set<std::string> accessed;
    visit(stmt, [&](const Insert& node) { accessed.insert(node.getRelation()); });
    visit(stmt, [&](const RelationOperation& node) { accessed.insert(node.getRelation()); });
    visit(stmt, [&](const RelationStatement& node) { accessed.insert(node.getRelation()); });
    visit(stmt, [&](const AbstractExistenceCheck& node) { accessed.insert(node.getRelation()); });
    visit(stmt, [&](const EmptinessCheck& node) { accessed.insert(node.getRelation()); });
    visit(stmt, [&](const PlanChoice& node) {
        accessed.insert(node.getRelation());
        accessed.insert(node.getOuterRelation());
    });
    visit(stmt, [&](const RelationSize& node) { accessed.insert(node.getRelation()); });
    visit(stmt, [&](const BinRelationStatement& node) {
        accessed.insert(node.getFirstRelation());
        accessed.insert(node.getSecondRelation());
    });
    return accessed;
}

std::set<std::string> Synthesiser::accessedUserDefinedFunctors(Statement& stmt) {
    std::set<std::string> accessed;
    visit(stmt, [&](const UserDefinedOperator& node) {
        const std::string& name = node.getName();
        accessed.insert(name);
    });
    auto visitAggregate = [&](const AbstractAggregate& op) {
        const Aggregator& aggregator = op.getAggregator();
        if (const auto* uda = as<UserDefinedAggregator>(aggregator)) {
            accessed.insert(uda->getName());
        }
    };
    visit(stmt, [&](const Aggregate& op) { visitAggregate(op); });
    visit(stmt, [&](const IndexAggregate& op) { visitAggregate(op); });
    return accessed;
};

namespace {

/** True if `node` may change relation `rel` (insert, erase, clear, swap, load, extend). */
bool writesRelation(const Node& node, const std::string& rel) {
    bool writes = false;
    visit(node, [&](const Insert& insert) { writes |= insert.getRelation() == rel; });
    visit(node, [&](const Erase& erase) { writes |= erase.getRelation() == rel; });
    visit(node, [&](const Clear& clear) { writes |= clear.getRelation() == rel; });
    visit(node, [&](const Swap& swap) {
        writes |= swap.getFirstRelation() == rel || swap.getSecondRelation() == rel;
    });
    visit(node, [&](const IO& io) { writes |= io.getRelation() == rel && io.get("operation") == "input"; });
    visit(node, [&](const MergeExtend& extend) {
        writes |= extend.getTargetRelation() == rel || extend.getSourceRelation() == rel;
    });
    return writes;
}

/** The statements of `stmt` in order, with nested sequences flattened. */
std::vector<const Statement*> flattenSequences(const Statement& stmt) {
    std::vector<const Statement*> out;
    if (const auto* seq = as<Sequence>(stmt)) {
        for (const auto* inner : seq->getStatements()) {
            const auto part = flattenSequences(*inner);
            out.insert(out.end(), part.begin(), part.end());
        }
    } else {
        out.push_back(&stmt);
    }
    return out;
}

/** True if `stmt` is FOR t IN src INSERT (t.0, .., t.n) INTO dst (also parallel). */
bool isCopy(const Statement& stmt, const std::string& src, const std::string& dst) {
    const auto* query = as<Query>(stmt);
    if (query == nullptr) {
        return false;
    }
    const Operation* op = &query->getOperation();
    if (typeid(*op) != typeid(Scan) && typeid(*op) != typeid(ParallelScan)) {
        return false;
    }
    const auto* scan = as<Scan>(op);
    const auto* insert = as<Insert>(&scan->getOperation());
    if (scan->getRelation() != src || insert == nullptr || typeid(*insert) != typeid(Insert) ||
            insert->getRelation() != dst) {
        return false;
    }
    const auto values = insert->getValues();
    for (std::size_t i = 0; i < values.size(); i++) {
        const auto* te = as<TupleElement>(values[i]);
        if (te == nullptr || te->getTupleId() != scan->getTupleId() || te->getElement() != i) {
            return false;
        }
    }
    return true;
}

/**
 * The swap of @delta_rel and @new_rel in `loop` after which @delta_rel holds exactly the tuples
 * the round added to rel, or nullptr. Requires: in the loop body (sequences flattened) the only statement
 * that changes rel is the copy of @new_rel into rel; the swap comes after that copy with no exit
 * in between.
 */
const Swap* streamSwapOf(const Loop& loop, const std::string& rel) {
    const auto stmts = flattenSequences(loop.getBody());
    const std::string delta = "@delta_" + rel;
    const std::string fresh = "@new_" + rel;
    std::size_t merges = 0, mergeAt = 0, swapAt = 0;
    const Swap* found = nullptr;
    for (std::size_t k = 0; k < stmts.size(); ++k) {
        if (isCopy(*stmts[k], fresh, rel)) {
            ++merges;
            mergeAt = k;
            continue;
        }
        if (const auto* swap = as<Swap>(stmts[k]);
                swap != nullptr && swap->getFirstRelation() == delta && swap->getSecondRelation() == fresh) {
            if (found != nullptr) {
                return nullptr;
            }
            found = swap;
            swapAt = k;
            continue;
        }
        if (writesRelation(*stmts[k], rel) || writesRelation(*stmts[k], delta)) {
            return nullptr;
        }
    }
    if (found == nullptr || merges != 1 || swapAt < mergeAt) {
        return nullptr;
    }
    for (std::size_t k = mergeAt + 1; k < swapAt; ++k) {
        bool exits = false;
        visit(*stmts[k], [&](const Exit&) { exits = true; });
        if (exits) {
            return nullptr;
        }
    }
    return found;
}

}  // namespace

void Synthesiser::planStreamedOutputs(const Program& prog) {
    for (const auto& sub : prog.getSubroutines()) {
        // the statements of the subroutine in order, nested sequences flattened
        const auto stmts = flattenSequences(*sub.second);
        for (std::size_t i = 0; i < stmts.size(); ++i) {
            const auto* io = as<IO>(stmts[i]);
            if (io == nullptr || io->get("operation") != "output") {
                continue;
            }
            const std::string& rel = io->getRelation();
            const auto* relation = lookup(rel);
            const auto rep = relation->getRepresentation();
            if (relation->getArity() == 0 || relation->getAuxiliaryArity() > 0 ||
                    rep == RelationRepresentation::EQREL || rep == RelationRepresentation::BTREE_DELETE ||
                    rep == RelationRepresentation::INFO) {
                continue;
            }
            // Streaming writes the rows in the order they are found. Only relations with a record
            // or ADT column, whose ids (and so the order of the written rows) already depend on
            // the timing of the evaluation threads; the order of other outputs stays as it is.
            bool timingOrdered = false;
            for (const auto& type : relation->getAttributeTypes()) {
                timingOrdered |= !type.empty() && (type[0] == 'r' || type[0] == '+');
            }
            if (!timingOrdered) {
                continue;
            }
            // the loop before this store; in between only clears of other relations and stores
            const Loop* loop = nullptr;
            for (std::size_t j = i; j-- > 0;) {
                if (const auto* found = as<Loop>(stmts[j])) {
                    loop = found;
                    break;
                }
                if (const auto* clear = as<Clear>(stmts[j]); clear != nullptr && clear->getRelation() != rel) {
                    continue;
                }
                if (const auto* other = as<IO>(stmts[j]); other != nullptr && other->get("operation") == "output") {
                    continue;
                }
                break;
            }
            if (loop == nullptr) {
                continue;
            }
            const Swap* swap = streamSwapOf(*loop, rel);
            if (swap == nullptr) {
                continue;
            }
            const std::size_t id = streamIds.size();
            streamIds[io] = id;
            streamLoops[loop].push_back(io);
            streamSwaps[swap].push_back(io);
        }
    }
}

void Synthesiser::generateCode(GenDb& db, const std::string& id, bool& withSharedLibrary) {
    // ---------------------------------------------------------------
    //                      Auto-Index Generation
    // ---------------------------------------------------------------
    const Program& prog = translationUnit.getProgram();
    auto& idxAnalysis = translationUnit.getAnalysis<IndexAnalysis>();
    splitOutput = db.isSplit();
    // the key set of a choice-domain relation lives in the class of the one subroutine that holds
    // all its claim-form inserts (the stratum of the relation)
    {
        std::map<std::string, std::set<std::string>> claimSubs;
        for (const auto& sub : prog.getSubroutines()) {
            visit(*sub.second, [&](const GuardedInsert& gi) {
                if (gi.isClaim()) {
                    claimSubs[gi.getClaimSet()].insert(sub.first);
                }
            });
        }
        visit(prog.getMain(), [&](const GuardedInsert& gi) {
            if (gi.isClaim()) {
                fatal("choice-domain insert into %s outside of a subroutine", gi.getRelation());
            }
        });
        for (const auto& [set, subs] : claimSubs) {
            if (subs.size() > 1) {
                fatal("choice-domain inserts into %s in %d subroutines", set, subs.size());
            }
        }
    }
    // adaptive main relations (leaders of the burst set layout of their @new/@delta relations)
    {
        auto& leaders = Relation::hybridLeaders();
        leaders.clear();
        for (auto rel : prog.getRelations()) {
            if (rel->getName().empty() || rel->getName()[0] == '@') {
                continue;
            }
            auto synRel = Relation::getSynthesiserRelation(*rel, idxAnalysis.getIndexSelection(rel->getName()));
            const auto* dr = dynamic_cast<const DirectRelation*>(synRel.get());
            if (dr != nullptr && dr->isHybrid()) {
                leaders[rel->getName()] = rel->getLayoutKeys();
            }
        }
    }
    Relation::probeMemoCode() = glb.config().has("probe-memo") && !glb.config().has("profile") &&
                                !glb.config().has("provenance");
    // ---------------------------------------------------------------
    //                      Code Generation
    // ---------------------------------------------------------------

    withSharedLibrary = false;

    // exit purges: the clears that end the program (after its last other statement), at the end
    // of the main program or of the last subroutine it calls
    exitClears.clear();
    if (!glb.config().has("no-skip-exit-purge") && !glb.config().has("profile") &&
            !glb.config().has("provenance")) {
        auto flatten = [](const ram::Statement& stmt, std::vector<const ram::Statement*>& out, auto& self) -> void {
            if (const auto* seq = as<ram::Sequence>(stmt)) {
                for (const auto* cur : seq->getStatements()) {
                    self(*cur, out, self);
                }
            } else {
                out.push_back(&stmt);
            }
        };
        std::vector<const ram::Statement*> mainBody;
        flatten(prog.getMain(), mainBody, flatten);
        std::size_t i = mainBody.size();
        while (i > 0 && (isA<ram::Clear>(mainBody[i - 1]) ||
                                (isA<ram::IO>(mainBody[i - 1]) &&
                                        as<ram::IO>(mainBody[i - 1])->get("operation") != "input"))) {
            if (const auto* clear = as<ram::Clear>(mainBody[i - 1])) {
                exitClears.insert(clear);
            }
            --i;
        }
        if (i > 0) {
            if (const auto* call = as<ram::Call>(mainBody[i - 1])) {
                const auto subs = prog.getSubroutines();
                std::string subName = call->getName();
                if (subName.rfind("stratum_", 0) == 0) {
                    subName = subName.substr(8);
                }
                auto it = subs.find(subName);
                std::size_t calls = 0;
                visit(prog.getMain(), [&](const ram::Call& c) { calls += c.getName() == call->getName() ? 1 : 0; });
                if (it != subs.end() && calls == 1) {
                    std::vector<const ram::Statement*> subBody;
                    flatten(*it->second, subBody, flatten);
                    // the trailing clears and stores (a store needs no clear of another relation)
                    for (std::size_t k = subBody.size(); k > 0; --k) {
                        const auto* st = subBody[k - 1];
                        if (const auto* clear = as<ram::Clear>(st)) {
                            exitClears.insert(clear);
                        } else if (const auto* io = as<ram::IO>(st)) {
                            if (io->get("operation") == "input") {
                                break;
                            }
                        } else {
                            break;
                        }
                    }
                }
            }
        }
    }

    std::string classname = "Sf_" + id;

    // generate C++ program
    std::string package_gen_version = "SOUFFLE_GENERATOR_VERSION \"";
    package_gen_version += PACKAGE_VERSION;
    package_gen_version += "\"";
    db.addGlobalDefine(package_gen_version);

    if (glb.config().has("verbose")) {
        db.addGlobalDefine("_SOUFFLE_STATS");
        db.addGlobalInclude("\"souffle/profile/ProfileEvent.h\"");
    }

    if (glb.config().has("provenance")) {
        db.addGlobalInclude("<mutex>");
        db.addGlobalInclude("\"souffle/provenance/Explain.h\"");
    }

    if (glb.config().has("live-profile")) {
        db.addGlobalInclude("<thread>");
        db.addGlobalInclude("\"souffle/profile/Tui.h\"");
    }

    db.addGlobalInclude("\"souffle/utility/MiscUtil.h\"");
    db.addGlobalInclude("\"souffle/io/AsyncIO.h\"");
    if (!glb.config().has("no-live")) {
        // live run data (LiveStats.h); --no-live generates no hooks
        db.addGlobalInclude(glb.config().has("autoplan") ? "\"souffle/utility/LiveAutoPlan.h\""
                                                         : "\"souffle/utility/LiveStats.h\"");
    }
    if (glb.config().has("profile") || glb.config().has("live-profile")) {
        db.addGlobalInclude("\"souffle/profile/Logger.h\"");
        db.addGlobalInclude("\"souffle/profile/ProfileEvent.h\"");
    }

    if (glb.config().has("generate-namespace")) {
        db.setNS(glb.config().get("generate-namespace"));
    } else {
        db.setNS("souffle");
    }

    // produce external definitions for user-defined functors
    std::map<std::string, std::tuple<TypeAttribute, std::vector<TypeAttribute>, bool>> functors;
    visit(prog, [&](const UserDefinedOperator& op) {
        if (functors.find(op.getName()) == functors.end()) {
            functors[op.getName()] = std::make_tuple(op.getReturnType(), op.getArgsTypes(), op.isStateful());
        }
        withSharedLibrary = true;
    });
    auto visitAggregate = [&](const AbstractAggregate& op) {
        const Aggregator& aggregator = op.getAggregator();
        if (const auto* uda = as<UserDefinedAggregator>(aggregator)) {
            functors[uda->getName()] =
                    std::make_tuple(uda->getReturnType(), uda->getArgsTypes(), uda->isStateful());
            withSharedLibrary = true;
        }
    };
    visit(prog, [&](const Aggregate& op) { visitAggregate(op); });
    visit(prog, [&](const IndexAggregate& op) { visitAggregate(op); });

    for (const auto& f : functors) {
        const std::string& name = f.first;

        const auto& functorTypes = f.second;
        const auto& returnType = std::get<0>(functorTypes);
        const auto& argsTypes = std::get<1>(functorTypes);
        const auto& stateful = std::get<2>(functorTypes);

        auto cppTypeDecl = [](TypeAttribute ty) -> char const* {
            switch (ty) {
                case TypeAttribute::Signed: return "souffle::RamSigned";
                case TypeAttribute::Unsigned: return "souffle::RamUnsigned";
                case TypeAttribute::Float: return "souffle::RamFloat";
                case TypeAttribute::Symbol: return "const char *";
                case TypeAttribute::ADT: fatal("adts cannot be used by user-defined functors");
                case TypeAttribute::Record: fatal("records cannot be used by user-defined functors");
            }

            UNREACHABLE_BAD_CASE_ANALYSIS
        };

        std::vector<std::string> argsTy;
        std::string retTy;
        if (stateful) {
            retTy = "souffle::RamDomain";
            argsTy.push_back("souffle::SymbolTable*");
            argsTy.push_back("souffle::RecordTable*");
            for (std::size_t i = 0; i < argsTypes.size(); i++) {
                argsTy.push_back("souffle::RamDomain");
            }
        } else {
            retTy = cppTypeDecl(returnType);
            for (auto ty : argsTypes) {
                argsTy.push_back(cppTypeDecl(ty));
            }
        }
        functor_signatures[name] = std::make_pair(argsTy, retTy);
        auto extern_decl = [&](std::ostream& os) {
            os << retTy << " " << name << "("
               << join(argsTy, ", ", [&](auto& out, const std::string ty) { out << ty; }) << ");\n";
        };

        extern_decl(db.externC());
    }

    // main class
    GenClass& mainClass = db.getClass(classname, fs::path(classname));
    mainClass.inherits("public SouffleProgram");
    mainClass.addInclude("\"souffle/CompiledSouffle.h\"");
    mainClass.addInclude("<any>");
    mainClass.isMain = true;

    auto function_ty = [&](std::string name) -> std::string {
        auto [argsTy, retTy] = functor_signatures[name];
        std::stringstream os;
        os << "std::function<" << retTy << "("
           << join(argsTy, ", ", [&](auto& out, const std::string ty) { out << ty; }) << ")>";
        return os.str();
    };
    auto functors_initialize = [&](std::ostream& os, std::string name) {
        auto [argsTy, retTy] = functor_signatures[name];
        os << name << " = functors::" << name << ";\n";
    };

    std::map<std::string, std::string> relationTypes;

    // Frozen lookups (souffle/datastructure/FrozenSet.h). A relation that is the target of an
    // exact all-column existence check in a subroutine that does not write it is final while
    // that subroutine runs: by stratification all its writes happen in subroutines that run
    // before. That subroutine seals the relation at its start (exact lookups may then use a
    // read-only membership structure); every subroutine that writes it drops the structure at
    // its start, and so do purge() and the end of the run. Writes: Insert (and GuardedInsert),
    // Erase, Swap and MergeExtend (both sides), IO other than output. A subroutine with a Call
    // seals nothing; a relation written by the main program outside subroutines gets nothing.
    // SOUFFLE_FROZEN_LOOKUP=0 (at compile time) turns this off.
    std::map<std::string, std::set<std::string>> frozenSealIn;  // subroutine -> relations
    std::map<std::string, std::set<std::string>> frozenDropIn;  // subroutine -> relations
    std::set<std::string> frozenRels;
    {
        auto& names = Relation::frozenLookupNames();
        names.clear();
        const char* fe = std::getenv("SOUFFLE_FROZEN_LOOKUP");
        const bool fzOn = !(fe != nullptr && std::string(fe) == "0") && !glb.config().has("provenance");
        auto writesOf = [&](const Node& n, bool& hasCall) {
            std::set<std::string> w;
            visit(n, [&](const Insert& x) { w.insert(x.getRelation()); });
            visit(n, [&](const Erase& x) { w.insert(x.getRelation()); });
            visit(n, [&](const Swap& x) {
                w.insert(x.getFirstRelation());
                w.insert(x.getSecondRelation());
            });
            visit(n, [&](const MergeExtend& x) {
                w.insert(x.getFirstRelation());
                w.insert(x.getSecondRelation());
            });
            visit(n, [&](const IO& x) {
                if (x.get("operation") != "output") {
                    w.insert(x.getRelation());
                }
            });
            visit(n, [&](const Call&) { hasCall = true; });
            return w;
        };
        if (fzOn) {
            bool mainCall = false;
            const auto mainWrites = writesOf(prog.getMain(), mainCall);
            std::map<std::string, std::set<std::string>> cand;
            std::map<std::string, std::set<std::string>> writes;
            for (auto& sub : prog.getSubroutines()) {
                bool hasCall = false;
                writes[sub.first] = writesOf(*sub.second, hasCall);
                if (hasCall) {
                    continue;
                }
                visit(*sub.second, [&](const ExistenceCheck& x) {
                    if (idxAnalysis.isTotalSignature(&x) && writes[sub.first].count(x.getRelation()) == 0 &&
                            mainWrites.count(x.getRelation()) == 0) {
                        cand[sub.first].insert(x.getRelation());
                        names.insert(x.getRelation());
                    }
                });
            }
            // keep the relations whose generated type supports it (plain set, no float column)
            for (const auto& name : std::set<std::string>(names)) {
                const ram::Relation* rel = nullptr;
                for (auto r : prog.getRelations()) {
                    if (r->getName() == name) {
                        rel = r;
                    }
                }
                if (rel != nullptr &&
                        Relation::getSynthesiserRelation(*rel, idxAnalysis.getIndexSelection(name))
                                ->hasFrozenLookup()) {
                    frozenRels.insert(name);
                } else {
                    names.erase(name);
                }
            }
            for (auto& sub : prog.getSubroutines()) {
                for (const auto& r : cand[sub.first]) {
                    if (frozenRels.count(r) > 0) {
                        frozenSealIn[sub.first].insert(r);
                    }
                }
                for (const auto& r : writes[sub.first]) {
                    if (frozenRels.count(r) > 0) {
                        frozenDropIn[sub.first].insert(r);
                    }
                }
            }
        }
    }

    // synthesise data-structures for relations
    for (auto rel : prog.getRelations()) {
        auto relationType =
                Relation::getSynthesiserRelation(*rel, idxAnalysis.getIndexSelection(rel->getName()));

        std::string typeName = relationType->getTypeName();
        generateRelationTypeStruct(db, std::move(relationType));

        relationTypes[getRelationName(*rel)] = typeName;

        db.usesDatastructure(mainClass, typeName);
    }

    std::set<std::string> loadRelations;
    std::set<const IO*> loadIOs;
    std::set<const IO*> storeIOs;

    // collect load/store operations/relations
    visit(prog, [&](const IO& io) {
        auto op = io.get("operation");
        if (op == "input") {
            loadRelations.insert(io.getRelation());
            loadIOs.insert(&io);
            loadIds.emplace(&io, loadIds.size());
        } else if (op == "printsize" || op == "output") {
            storeRelations.insert(io.getRelation());
            storeIOs.insert(&io);
        } else {
            assert("wrong I/O operation");
        }
    });

    if (!glb.config().has("no-stream-outputs") && !glb.config().has("profile") &&
            !glb.config().has("provenance")) {
        planStreamedOutputs(prog);
    }

    // identify relations used by each subroutines
    std::multimap<std::string /* stratum_* */, std::string> subroutineUses;

    // generate class for each subroutine
    std::vector<std::pair<std::string, std::string>> subroutineInits;
    for (auto& sub : prog.getSubroutines()) {
        GenClass& gen = db.getClass(convertStratumIdent("Stratum_" + sub.first),
                fs::path(convertStratumIdent("Stratum_" + sub.first)));
        mainClass.addDependency(gen);

        auto accessedRels = accessedRelations(*sub.second);
        auto accessedFunctors = accessedUserDefinedFunctors(*sub.second);

        gen.addInclude("\"souffle/SouffleInterface.h\"");
        gen.addInclude("\"souffle/SignalHandler.h\"");

        GenFunction& constructor = gen.addConstructor(Visibility::Public);

        enum Mode { Reference, Relation };
        std::vector<std::tuple<Mode, std::string /*name*/, std::string /*type*/>> args;
        args.push_back(std::make_tuple(Reference, "symTable", "SymbolTable"));
        args.push_back(std::make_tuple(Reference, "recordTable", "RecordTable"));
        args.push_back(std::make_tuple(Reference, "regexCache", "ConcurrentCache<std::string,std::regex>"));
        args.push_back(std::make_tuple(Reference, "pruneImdtRels", "bool"));
        args.push_back(std::make_tuple(Reference, "performIO", "bool"));
        args.push_back(std::make_tuple(Reference, "signalHandler", "SignalHandler*"));
        args.push_back(std::make_tuple(Reference, "iter", "std::atomic<std::size_t>"));
        args.push_back(std::make_tuple(Reference, "ctr", "std::atomic<RamDomain>"));
        args.push_back(std::make_tuple(Reference, "inputDirectory", "std::string"));
        args.push_back(std::make_tuple(Reference, "outputDirectory", "std::string"));
        args.push_back(std::make_tuple(Reference, "asyncIO", "AsyncIO"));
        for (std::string rel : accessedRels) {
            std::string name = getRelationName(lookup(rel));
            std::string tyname = relationTypes[name];
            args.push_back(std::make_tuple(Relation, name, tyname));
            db.usesDatastructure(gen, tyname);
        }
        for (std::string fn : accessedFunctors) {
            args.push_back(std::make_tuple(Reference, fn, function_ty(fn)));
        }

        for (auto arg : args) {
            Mode kind;
            std::string name, ty;
            std::tie(kind, name, ty) = arg;
            constructor.setNextArg(ty + std::string("&"), name);

            constructor.setNextInitializer(
                    name, (kind == Relation ? std::string("&") : std::string("")) + name);

            gen.addField(ty + (kind == Relation ? "*" : "&"), name, Visibility::Private);
        }
        std::stringstream initStr;
        initStr << join(args, ",", [&](auto& out, const auto arg) {
            Mode kind;
            std::string name, ty;
            std::tie(kind, name, ty) = arg;
            out << (kind == Relation ? "*" : "") << name;
        });
        subroutineInits.push_back(std::make_pair(sub.first, initStr.str()));

        GenFunction& run = gen.addFunction("run", Visibility::Public);
        run.setRetType("void");
        run.setNextArg("[[maybe_unused]] const std::vector<RamDomain>&", "args");
        run.setNextArg("[[maybe_unused]] std::vector<RamDomain>&", "ret");

        bool needLock = false;
        visit(*sub.second, [&](const SubroutineReturn&) { needLock = true; });
        if (needLock) {
            run.body() << "std::mutex lock;\n";
        }
        SubroutineUsingStdRegex = false;
        SubroutineUsingSubstr = false;
        // key sets of the choice-domain relations whose claim-form inserts are in this subroutine:
        // fields of its class, emptied when it ends (no claim on them is made after that)
        std::map<std::string, std::size_t> claimSets;
        visit(*sub.second, [&](const GuardedInsert& gi) {
            if (gi.isClaim()) {
                claimSets[gi.getClaimSet()] = gi.getClaimKeys().size();
            }
        });
        if (!claimSets.empty()) {
            gen.addInclude("\"souffle/datastructure/BTree.h\"");
        }
        for (const auto& [set, k] : claimSets) {
            gen.addField("souffle::btree_set<Tuple<RamDomain," + std::to_string(k) + ">>",
                    choiceKeySetName(set), Visibility::Private);
        }
        // frozen lookups: drop for the relations this subroutine writes, seal for the final ones it reads
        for (const auto& r : frozenDropIn[sub.first]) {
            run.body() << getRelationName(lookup(r)) << "->frozenDrop();\n";
        }
        for (const auto& r : frozenSealIn[sub.first]) {
            run.body() << getRelationName(lookup(r)) << "->frozenSeal();\n";
        }
        // emit code for subroutine; split output outlines its large rules (not with a lock, which
        // the subroutine's returns share)
        currentClass = &gen;
        outlineParts = splitOutput && !needLock;
        emitCode(run.body(), *sub.second);
        outlineParts = false;
        if (!needLock) {
            for (const auto& [set, k] : claimSets) {
                run.body() << choiceKeySetName(set) << ".clear();\n";
            }
        }
        // issue end of subroutine
        UsingStdRegex |= SubroutineUsingStdRegex;

        if (SubroutineUsingStdRegex) {
            // regex wrapper
            GenFunction& wrapper = gen.addFunction("regex_wrapper", Visibility::Private);
            wrapper.setRetType("inline bool");
            wrapper.setNextArg("const std::string&", "pattern");
            wrapper.setNextArg("const std::string&", "text");
            wrapper.body()
                    << "   bool result = false; \n"
                    << "   try { result = std::regex_match(text, regexCache.getOrCreate(pattern)); } "
                       "catch(...) { "
                       "\n"
                    << "     std::cerr << \"warning: wrong pattern provided for match(\\\"\" << pattern << "
                       "\"\\\",\\\"\" "
                       "<< text << \"\\\").\\n\";\n}\n"
                    << "   return result;\n";
        }

        if (!regexes.empty()) {
            gen.addField("std::vector<std::regex>", "regexes", Visibility::Private);
            std::stringstream rst;
            // we need to collect the patterns first and place each
            // one into the correct slot
            std::vector<std::string> patterns;
            patterns.resize(regexes.size());
            for (const auto& pi : regexes) {
                patterns.at(pi.second) = pi.first;
            }
            rst << "{\n";
            for (const auto& p : patterns) {
                rst << "  std::regex(" << raw_str(p) << "),\n";
            }
            rst << "}";

            constructor.setNextInitializer("regexes", rst.str());
            regexes.clear();
        }

        // substring wrapper
        if (SubroutineUsingSubstr) {
            GenFunction& wrapper = gen.addFunction("substr_wrapper", Visibility::Private);
            wrapper.setRetType("inline std::string");
            wrapper.setNextArg("const std::string&", "str");
            wrapper.setNextArg("std::size_t", "idx");
            wrapper.setNextArg("std::size_t", "len");
            wrapper.body() << "std::string result; \n"
                           << "try { result = str.substr(idx,len); } catch(std::out_of_range&) { \n"
                           << "  std::cerr << \"warning: wrong index position provided by substr(\\\"\";\n"
                           << "  std::cerr << str << \"\\\",\" << (int32_t)idx << \",\" << (int32_t)len << "
                              "\") functor.\\n\";\n"
                           << "} return result;\n";
        }
    }

    GenFunction& constructor = mainClass.addConstructor(Visibility::Public);
    constructor.setIsConstructor();

    if (glb.config().has("profile")) {
        mainClass.addField("std::string", "profiling_fname", Visibility::Public);
        constructor.setNextArg("std::string", "pf", std::make_optional("\"profile.log\""));
        constructor.setNextInitializer("profiling_fname", "std::move(pf)");
    }

    // issue symbol table with string constants
    visit(prog, [&](const StringConstant& sc) { convertSymbol2Idx(sc.getConstant()); });
    std::stringstream st;
    if (!symbolMap.empty()) {
        st << "{\n";
        for (const auto& x : symbolIndex) {
            st << "  " << raw_str(x) << ",\n";
        }
        st << "}";
    }
    mainClass.addField("SymbolTableImpl", "symTable", Visibility::Private);
    constructor.setNextInitializer("symTable", st.str());

    // declare record table
    std::stringstream rt;
    rt << "SpecializedRecordTable<0";
    for (std::size_t arity : arities) {
        if (arity > 0) {
            rt << "," << arity;
        }
    }
    rt << ">";
    mainClass.addField(rt.str(), "recordTable", Visibility::Private);
    constructor.setNextInitializer("recordTable", "");

    mainClass.addField("ConcurrentCache<std::string,std::regex>", "regexCache", Visibility::Private);
    constructor.setNextInitializer("regexCache", "");

    if (glb.config().has("profile")) {
        std::size_t numFreq = 0;
        visit(prog, [&](const Statement&) { numFreq++; });
        mainClass.addField("std::size_t", "freqs[" + std::to_string(numFreq) + "]", Visibility::Private);
        constructor.setNextInitializer("freqs", "");
        std::size_t numRead = 0;
        for (auto rel : prog.getRelations()) {
            if (!rel->isTemp()) {
                numRead++;
            }
        }
        mainClass.addField("std::size_t", "reads[" + std::to_string(numRead) + "]", Visibility::Private);
        constructor.setNextInitializer("reads", "");
    }

    for (const auto& f : functors) {
        const std::string& name = f.first;
        mainClass.addField(function_ty(name), name, Visibility::Private);
    }

    int relCtr = 0;
    for (auto rel : prog.getRelations()) {
        // get some table details
        const std::string& datalogName = rel->getName();
        const std::string& cppName = getRelationName(*rel);

        auto relationType =
                Relation::getSynthesiserRelation(*rel, idxAnalysis.getIndexSelection(datalogName));
        const std::string& type = relationType->getTypeName();

        // defining table
        mainClass.addField("Own<" + type + ">", cppName, Visibility::Private);
        constructor.setNextInitializer(cppName, "mk<" + type + ">()");
        if (!rel->isTemp()) {
            std::stringstream ty, init, wrapper_name;
            ty << "souffle::RelationWrapper<" << type << ">";
            wrapper_name << "wrapper_" << cppName;

            auto strLitAry = [](auto&& xs) {
                std::stringstream ss;
                ss << "std::array<const char *," << xs.size() << ">{{"
                   << join(xs, ",", [](auto&& os, auto&& x) { os << '"' << x << '"'; }) << "}}";
                return ss.str();
            };

            auto foundIn = [&](auto&& set) { return contains(set, rel->getName()) ? "true" : "false"; };

            init << relCtr++ << ", *" << cppName << ", *this, \"" << datalogName << "\", "
                 << strLitAry(rel->getAttributeTypes()) << ", " << strLitAry(rel->getAttributeNames()) << ", "
                 << rel->getAuxiliaryArity();
            constructor.body() << "addRelation(\"" << datalogName << "\", wrapper_" << cppName << ", "
                               << foundIn(loadRelations) << ", " << foundIn(storeRelations) << ");\n";

            mainClass.addField(ty.str(), wrapper_name.str(), Visibility::Private);
            constructor.setNextInitializer(wrapper_name.str(), init.str());
        }
    }

    // parallel IO; declared after the relations so that its threads stop first
    mainClass.addField("AsyncIO", "asyncIO", Visibility::Private);

    for (auto [name, value] : subroutineInits) {
        std::string clName = convertStratumIdent("Stratum_" + name);
        std::string fName = convertStratumIdent("stratum_" + name);
        mainClass.addField(clName, fName, Visibility::Private);
        constructor.setNextInitializer(fName, value);
    }

    if (glb.config().has("profile")) {
        constructor.body() << "ProfileEventSingleton::instance().setOutputFile(profiling_fname);\n";
    }

    for (const auto& f : functors) {
        const std::string& name = f.first;
        functors_initialize(constructor.body(), name);
    }

    // -- destructor --
    GenFunction& destructor = mainClass.addFunction("~" + classname, Visibility::Public);
    destructor.setIsConstructor();

    // issue state variables for the evaluation
    //
    // Improve compile time by storing the signal handler in one loc instead of
    // emitting thousands of `SignalHandler::instance()`. The volume of calls
    // makes GVN and register alloc very expensive, even if the call is inlined.
    mainClass.addField("std::string", "inputDirectory", Visibility::Private);
    mainClass.addField("std::string", "outputDirectory", Visibility::Private);
    mainClass.addField("SignalHandler*", "signalHandler", Visibility::Private, "{SignalHandler::instance()}");
    mainClass.addField("std::atomic<RamDomain>", "ctr", Visibility::Private, "{}");
    mainClass.addField("std::atomic<std::size_t>", "iter", Visibility::Private, "{}");

    GenFunction& runFunction = mainClass.addFunction("runFunction", Visibility::Private);
    runFunction.setRetType("void");
    runFunction.setNextArg("std::string", "inputDirectoryArg");
    runFunction.setNextArg("std::string", "outputDirectoryArg");
    runFunction.setNextArg("bool", "performIOArg");
    runFunction.setNextArg("bool", "pruneImdtRelsArg");

    runFunction.body() << R"_(
    this->inputDirectory  = std::move(inputDirectoryArg);
    this->outputDirectory = std::move(outputDirectoryArg);
    this->performIO       = performIOArg;
    this->pruneImdtRels   = pruneImdtRelsArg;

    // set default threads (in embedded mode)
    // if this is not set, and omp is used, the default omp setting of number of cores is used.
#if defined(_OPENMP)
    if (0 < getNumThreads()) { omp_set_num_threads(static_cast<int>(getNumThreads())); }
#endif

    signalHandler->set();
)_";
    if (glb.config().has("verbose")) {
        runFunction.body() << "signalHandler->enableLogging();\n";
    }

    // burst set layout (Hybrid.h): each follower (@new/@delta of an adaptive relation) asks its
    // leader whether a big flush or merge goes straight into set layout
    for (auto rel : prog.getRelations()) {
        auto synRel = Relation::getSynthesiserRelation(*rel, idxAnalysis.getIndexSelection(rel->getName()));
        const auto* dr = dynamic_cast<const DirectRelation*>(synRel.get());
        if (dr == nullptr || !dr->isFollower()) {
            continue;
        }
        runFunction.body() << getRelationName(*rel) << "->hybFollow(*"
                           << getRelationName(lookup(DirectRelation::leaderName(rel->getName()))) << ");\n";
    }

    // live run data (LiveStats.h): sizes of the relations with an O(1) size(), sampled by a
    // background thread; the program starts it only when run standalone (main) and not disabled
    const bool liveOn = !glb.config().has("no-live");
    if (liveOn) {
        auto& body = runFunction.body();
        body << "std::unique_ptr<souffle::live::Session> liveSession;\n";
        body << "if (souffle::live::allowed()) {\n";
        body << "liveRegisterRules();\n";
        body << "std::vector<souffle::live::RelSize> liveRels;\n";
        for (auto rel : prog.getRelations()) {
            if (!liveSizeCheap(*rel)) {
                continue;
            }
            const std::string relName = getRelationName(*rel);
            body << "liveRels.push_back({" << raw_str(rel->getName()) << ", nullptr, &*" << relName
                 << ", &souffle::live::sizeThunk<std::decay_t<decltype(*" << relName << ")>>});\n";
        }
        body << "if (souffle::memdump::on()) {\n";
        for (auto rel : prog.getRelations()) {
            const std::string relName = getRelationName(*rel);
            body << "souffle::memdump::add(" << raw_str(rel->getName()) << ", &*" << relName << ");\n";
        }
        body << "}\n";
        body << "liveSession = std::make_unique<souffle::live::Session>(outputDirectory, std::move(liveRels), "
             << raw_str(baseName(glb.config().get(""))) << ", getNumThreads()"
             << (glb.config().has("autoplan") ? ", souffle::live::autoplanCounts()" : "") << ");\n";
        body << "}\n";
    }

    // parallel IO (--io-jobs): start the IO threads and queue all loads
    {
        auto printDirectives = [&](std::ostream& out, const std::map<std::string, std::string>& registry) {
            out << "{";
            bool first = true;
            for (const auto& [key, value] : registry) {
                out << (first ? "" : ",") << "{" << raw_str(key) << "," << raw_str(value) << "}";
                first = false;
            }
            out << "}";
        };
        auto& body = runFunction.body();
        body << "{\n";
        body << "const std::size_t ioJobs = performIO ? AsyncIO::resolveJobs(getNumIOJobs(), getNumThreads()) : 1;\n";
        body << "const std::size_t evalLanes = AsyncIO::evaluationLanes(getNumThreads());\n";
        body << "if (ioJobs > 1) {\n";
        body << "symTable.setNumLanes(evalLanes + ioJobs);\n";
        body << "recordTable.setNumLanes(evalLanes + ioJobs);\n";
        body << "if (const std::size_t n = AsyncIO::symbolReserveHint()) { symTable.reserve(n); }\n";
        body << "}\n";
        body << "asyncIO.start(ioJobs, evalLanes);\n";
        body << "if (asyncIO.enabled()) {\n";
        for (const IO* io : storeIOs) {
            if (io->get("operation") != "output") {
                continue;
            }
            body << "{std::map<std::string, std::string> directiveMap(";
            printDirectives(body, io->getDirectives());
            body << ");\n";
            body << R"_(if (outputDirectory == "-"){)_";
            body << R"_(directiveMap["IO"] = "stdout"; directiveMap["headers"] = "true";)_";
            body << "}\n";
            body << R"_(else if (!outputDirectory.empty()) {)_";
            body << R"_(directiveMap["output-dir"] = outputDirectory;)_";
            body << "}\n";
            body << "asyncIO.addStoreTarget(directiveMap);}\n";
        }
        // loads in program order: strata in the order main calls them
        std::vector<const IO*> orderedLoads;
        std::set<const IO*> seenLoads;
        auto collectLoads = [&](const Node& node) {
            visit(node, [&](const IO& io) {
                if (io.get("operation") == "input" && seenLoads.insert(&io).second) {
                    orderedLoads.push_back(&io);
                }
            });
        };
        const auto subroutines = prog.getSubroutines();
        visit(prog.getMain(), [&](const Call& call) {
            std::string name = call.getName();
            const std::string prefix = "stratum_";
            if (name.compare(0, prefix.size(), prefix) == 0) {
                name = name.substr(prefix.size());
            }
            auto it = subroutines.find(name);
            if (it != subroutines.end()) {
                collectLoads(*it->second);
            }
        });
        collectLoads(prog);
        if (!orderedLoads.empty()) {
            mainClass.addInclude("\"souffle/io/IOSystem.h\"", true);
        }
        for (const IO* io : orderedLoads) {
            const std::string relName = getRelationName(lookup(io->getRelation()));
            body << "{std::map<std::string, std::string> directiveMap(";
            printDirectives(body, io->getDirectives());
            body << ");\n";
            body << R"_(if (!inputDirectory.empty()) {)_";
            body << R"_(directiveMap["fact-dir"] = inputDirectory;)_";
            body << "}\n";
            body << "auto* relPtr = &*" << relName << ";\n";
            body << "asyncIO.prefetch(" << loadIds.at(io) << ", relPtr, directiveMap, "
                 << "[this, relPtr, directiveMap]() {\n"
                 << (glb.config().has("no-live") ? std::string() : liveIoScope("load", io->getRelation(), "relPtr",
                                     liveSizeCheap(*lookup(io->getRelation()))))
                 << "IOSystem::getInstance().getReader(directiveMap, symTable, recordTable)"
                 << "->readAll(*relPtr);\n"
                 << "}, " << raw_str(io->getRelation()) << ");}\n";
        }
        body << "asyncIO.startPrefetched(&symTable, &recordTable);\n";
        body << "}\n";
        body << "}\n";
    }

    // add actual program body
    runFunction.body() << "// -- query evaluation --\n";
    if (glb.config().has("profile")) {
        runFunction.body() << "ProfileEventSingleton::instance().startTimer();\n"
                           << R"_(ProfileEventSingleton::instance().makeTimeEvent("@time;starttime");)_"
                           << '\n'
                           << "{\n"
                           << R"_(Logger logger("@runtime;", 0);)_" << '\n';
        // Store count of relations
        std::size_t relationCount = 0;
        for (auto rel : prog.getRelations()) {
            if (rel->getName()[0] != '@') {
                ++relationCount;
            }
        }
        // Store configuration
        runFunction.body()
                << R"_(ProfileEventSingleton::instance().makeConfigRecord("relationCount", std::to_string()_"
                << relationCount << "));";
    }

    // emit code
    currentClass = &mainClass;
    emitCode(runFunction.body(), prog.getMain());
    // join pending parallel IO (stores still being written)
    runFunction.body() << "asyncIO.waitAll();\n";
    if (liveOn) {
        runFunction.body() << "if (liveSession) liveSession->stop();\n";
    }
    // frozen lookups end with the run (the interface may change the relations afterwards)
    for (const auto& r : frozenRels) {
        runFunction.body() << getRelationName(lookup(r)) << "->frozenDrop();\n";
    }

    if (glb.config().has("profile")) {
        runFunction.body() << "}\n"
                           << "ProfileEventSingleton::instance().stopTimer();\n"
                           << "dumpFreqs();\n";
    }

    // add code printing hint statistics
    runFunction.body() << "\n// -- relation hint statistics --\n";

    if (glb.config().has("verbose")) {
        for (auto rel : prog.getRelations()) {
            auto name = getRelationName(*rel);
            runFunction.body() << "std::cout << \"Statistics for Relation " << name << ":\\n\";\n"
                               << name << "->printStatistics(std::cout);\n"
                               << "std::cout << \"\\n\";\n";
        }
    }

    runFunction.body() << "asyncIO.stopAtEnd(souffle::exitAfterRun());\n";
    runFunction.body() << "signalHandler->reset();\n";

    // add methods to run with and without performing IO (mainly for the interface)
    GenFunction& run = mainClass.addFunction("run", Visibility::Public);
    run.setOverride();
    run.setRetType("void");
    run.body() << "runFunction(\"\", \"\", false, false);\n";

    GenFunction& runAll = mainClass.addFunction("runAll", Visibility::Public);
    runAll.setOverride();
    runAll.setRetType("void");
    runAll.setNextArg("std::string", "inputDirectoryArg", std::make_optional("\"\""));
    runAll.setNextArg("std::string", "outputDirectoryArg", std::make_optional("\"\""));
    runAll.setNextArg("bool", "performIOArg", std::make_optional("true"));
    runAll.setNextArg("bool", "pruneImdtRelsArg", std::make_optional("true"));
    if (glb.config().has("live-profile")) {
        runAll.body() << "std::thread profiler([]() { profile::Tui().runProf(); });\n";
    }
    runAll.body() << "runFunction(inputDirectoryArg, outputDirectoryArg, performIOArg, pruneImdtRelsArg);\n";
    if (glb.config().has("live-profile")) {
        runAll.body() << "if (profiler.joinable()) { profiler.join(); }\n";
    }

    // issue printAll method
    GenFunction& printAll = mainClass.addFunction("printAll", Visibility::Public);
    printAll.setOverride();
    printAll.setRetType("void");
    printAll.setNextArg("[[maybe_unused]] std::string", "outputDirectoryArg", std::make_optional("\"\""));

    // print directives as C++ initializers
    auto printDirectives = [&](std::ostream& o, const std::map<std::string, std::string>& registry) {
        auto cur = registry.begin();
        if (cur == registry.end()) {
            return;
        }
        o << "{{" << raw_str(cur->first) << "," << raw_str(cur->second) << "}";
        ++cur;
        for (; cur != registry.end(); ++cur) {
            o << ",{" << raw_str(cur->first) << "," << raw_str(cur->second) << "}";
        }
        o << '}';
    };

    for (auto store : storeIOs) {
        auto const& directive = store->getDirectives();
        printAll.body() << "try {";
        printAll.body() << "std::map<std::string, std::string> directiveMap(";
        printDirectives(printAll.body(), directive);
        printAll.body() << ");\n";
        printAll.body() << R"_(if (!outputDirectoryArg.empty()) {)_";
        printAll.body() << R"_(directiveMap["output-dir"] = outputDirectoryArg;)_";
        printAll.body() << "}\n";
        printAll.body() << "IOSystem::getInstance().getWriter(";
        printAll.body() << "directiveMap, symTable, recordTable";
        printAll.body() << ")->writeAll(*" << getRelationName(lookup(store->getRelation())) << ");\n";

        printAll.body() << "} catch (std::exception& e) {std::cerr << e.what();exit(1);}\n";
    }

    // issue loadAll method
    GenFunction& loadAll = mainClass.addFunction("loadAll", Visibility::Public);
    loadAll.setOverride();
    loadAll.setRetType("void");
    loadAll.setNextArg("[[maybe_unused]] std::string", "inputDirectoryArg", std::make_optional("\"\""));

    for (auto load : loadIOs) {
        loadAll.body() << "try {";
        loadAll.body() << "std::map<std::string, std::string> directiveMap(";
        printDirectives(loadAll.body(), load->getDirectives());
        loadAll.body() << ");\n";
        loadAll.body() << R"_(if (!inputDirectoryArg.empty()) {)_";
        loadAll.body() << R"_(directiveMap["fact-dir"] = inputDirectoryArg;)_";
        loadAll.body() << "}\n";
        loadAll.body() << "IOSystem::getInstance().getReader(";
        loadAll.body() << "directiveMap, symTable, recordTable";
        loadAll.body() << ")->readAll(*" << getRelationName(lookup(load->getRelation()));
        loadAll.body() << ");\n";
        loadAll.body() << "} catch (std::exception& e) {std::cerr << \"Error loading " << load->getRelation()
                       << " data: \" << e.what() << "
                          "'\\n';\nexit(1);\n}\n";
    }

    // issue dump methods
    auto dumpRelation = [&](std::ostream& os, const ram::Relation& ramRelation) {
        const auto& relName = getRelationName(ramRelation);
        const auto& name = ramRelation.getName();
        const auto& attributesTypes = ramRelation.getAttributeTypes();

        Json relJson = Json::object{{"arity", static_cast<long long>(attributesTypes.size())},
                {"auxArity", static_cast<long long>(0)},
                {"types", Json::array(attributesTypes.begin(), attributesTypes.end())}};

        Json types = Json::object{{"relation", relJson}};

        os << "try {";
        os << "std::map<std::string, std::string> rwOperation;\n";
        os << "rwOperation[\"IO\"] = \"stdout\";\n";
        os << R"(rwOperation["name"] = ")" << name << "\";\n";
        os << "rwOperation[\"types\"] = ";
        os << raw_str(types.dump());
        os << ";\n";
        os << "IOSystem::getInstance().getWriter(";
        os << "rwOperation, symTable, recordTable";
        os << ")->writeAll(*" << relName << ");\n";
        os << "} catch (std::exception& e) {std::cerr << e.what();exit(1);}\n";
    };

    // dump inputs
    GenFunction& dumpInputs = mainClass.addFunction("dumpInputs", Visibility::Public);
    dumpInputs.setOverride();
    dumpInputs.setRetType("void");
    for (auto load : loadIOs) {
        dumpRelation(dumpInputs.body(), *lookup(load->getRelation()));
    }

    // dump outputs
    GenFunction& dumpOutputs = mainClass.addFunction("dumpOutputs", Visibility::Public);
    dumpOutputs.setOverride();
    dumpOutputs.setRetType("void");
    for (auto store : storeIOs) {
        dumpRelation(dumpOutputs.body(), *lookup(store->getRelation()));
    }

    GenFunction& getSymbolTable = mainClass.addFunction("getSymbolTable", Visibility::Public);
    getSymbolTable.setOverride();
    getSymbolTable.setRetType("SymbolTable&");
    getSymbolTable.body() << "return symTable;\n";

    GenFunction& getRecordTable = mainClass.addFunction("getRecordTable", Visibility::Public);
    getRecordTable.setOverride();
    getRecordTable.setRetType("RecordTable&");
    getRecordTable.body() << "return recordTable;\n";

    GenFunction& setNumThreads = mainClass.addFunction("setNumThreads", Visibility::Public);
    setNumThreads.setRetType("void");
    setNumThreads.setNextArg("std::size_t", "numThreadsValue");

    setNumThreads.body() << "SouffleProgram::setNumThreads(numThreadsValue);\n";
    setNumThreads.body() << "symTable.setNumLanes(getNumThreads());\n";
    setNumThreads.body() << "recordTable.setNumLanes(getNumThreads());\n";
    setNumThreads.body() << "regexCache.setNumLanes(getNumThreads());\n";

    if (!prog.getSubroutines().empty()) {
        // generate subroutine adapter
        GenFunction& executeSubroutine = mainClass.addFunction("executeSubroutine", Visibility::Public);
        executeSubroutine.setRetType("void");
        executeSubroutine.setOverride();
        executeSubroutine.setNextArg("std::string", "name");
        executeSubroutine.setNextArg("const std::vector<RamDomain>&", "args");
        executeSubroutine.setNextArg("std::vector<RamDomain>&", "ret");

        for (auto& sub : prog.getSubroutines()) {
            executeSubroutine.body() << "if (name == \"" << sub.first << "\") {\n"
                                     << convertStratumIdent("stratum_" + sub.first) << ".run(args, ret);\n"
                                     << "return;"
                                     << "}\n";
        }
        executeSubroutine.body() << "fatal((\"unknown subroutine \" + name).c_str());\n";
    }

    // dumpFreqs method
    //  Frequency counts must be emitted after subroutines otherwise lookup tables
    //  are not populated.
    if (glb.config().has("profile")) {
        GenFunction& dumpFreqs = mainClass.addFunction("dumpFreqs", Visibility::Private);
        dumpFreqs.setRetType("void");

        for (auto const& cur : idxMap) {
            dumpFreqs.body() << "  ProfileEventSingleton::instance().makeQuantityEvent(" << raw_str(cur.first)
                             << ", freqs[" << cur.second << "],0);\n";
        }
        for (auto const& cur : neIdxMap) {
            dumpFreqs.body() << "  ProfileEventSingleton::instance().makeQuantityEvent("
                             << raw_str("@relation-reads;" + cur.first) << ", reads[" << cur.second
                             << "],0);\n";
        }
    }

    GenClass& factory = db.getClass("factory_" + classname, fs::path("factory_" + classname));
    factory.addInclude("\"souffle/SouffleInterface.h\"");
    factory.addDependency(mainClass, true);
    factory.inherits("souffle::ProgramFactory");
    GenFunction& newInstance = factory.addFunction("newInstance", Visibility::Public);
    newInstance.setRetType("souffle::SouffleProgram*");
    newInstance.body() << "return new " << db.getNS() << "::" << classname << "();\n";
    GenFunction& factoryConstructor = factory.addConstructor(Visibility::Public);
    factoryConstructor.setNextInitializer("souffle::ProgramFactory", "\"" + id + "\"");

    std::ostream& hook = mainClass.hooks();
    std::ostream& factory_hook = factory.hooks();

    // hidden hooks
    hook << "namespace souffle {\n";
    hook << "SouffleProgram *newInstance_" << id << "(){return new " << db.getNS() << "::" << classname
         << ";}\n";
    hook << "SymbolTable *getST_" << id << "(SouffleProgram *p){return &reinterpret_cast<" << db.getNS(false)
         << "::" << classname << "*>(p)->getSymbolTable();}\n";

    hook << "} // namespace souffle\n";

    factory_hook << "namespace souffle {\n";
    factory_hook << "\n#ifdef __EMBEDDED_SOUFFLE__\n";
    factory_hook << "extern \"C\" {\n";
    factory_hook << db.getNS(false) << "::factory_" << classname << " __factory_" << classname
                 << "_instance;\n";
    factory_hook << "}\n";
    factory_hook << "#endif\n";
    factory_hook << "} // namespace souffle\n";

    if (!glb.config().has("no-live")) {
        // the rule versions met while emitting the code (DebugInfo), for the live data header
        GenFunction& reg = mainClass.addFunction("liveRegisterRules", Visibility::Private);
        reg.setRetType("void");
        if (liveRules.empty()) {
            reg.body() << "souffle::live::registerRules(nullptr, 0);\n";
        } else {
            reg.body() << "static const souffle::live::RuleInfo table[] = {\n";
            for (const auto& [rel, text] : liveRules) {
                reg.body() << "{" << raw_str(rel) << ", " << raw_str(text) << "},\n";
            }
            reg.body() << "};\n";
            reg.body() << "souffle::live::registerRules(table, " << liveRules.size() << ");\n";
        }
    }
    hook << "\n#ifndef __EMBEDDED_SOUFFLE__\n";
    hook << "#include \"souffle/CompiledOptions.h\"\n";
    hook << "#include \"souffle/utility/WaitPolicy.h\"\n";

    hook << "int main(int argc, char** argv)\n{\n";
    hook << "souffle::defaultPassiveWait(argv);\n";
    hook << "try{\n";

    // parse arguments
    hook << "souffle::CmdOptions opt(";
    hook << raw_str(glb.config().get("")) << ",\n";
    hook << raw_str("") << ",\n";
    hook << raw_str("") << ",\n";
    if (glb.config().has("profile")) {
        hook << "true,\n";
        hook << raw_str(glb.config().get("profile")) << ",\n";
    } else {
        hook << "false,\n";
        hook << raw_str("") << ",\n";
    }
    hook << std::stoi(glb.config().get("jobs"));
    if (glb.config().has("io-jobs") && !glb.config().get("io-jobs").empty()) {
        hook << ", " << std::stoi(glb.config().get("io-jobs"));
    }
    hook << ");\n";

    if (!glb.config().has("no-live")) {
        // live run data on unless --no-live (removed before parsing) or SOUFFLE_LIVE=0
        hook << "argc = souffle::live::stripArgs(argc, argv);\n";
    }
    hook << "if (!opt.parse(argc,argv)) return 1;\n";

    const std::string qualifiedClass =
            (db.getNS(false).empty() ? std::string() : db.getNS(false) + "::") + classname;
    if (glb.config().has("profile")) {
        hook << qualifiedClass + " obj(opt.getProfileName());\n";
    } else if (glb.config().has("provenance")) {
        hook << qualifiedClass + " obj;\n";
    } else {
        // The program object is not destroyed at exit: freeing every relation tuple by tuple
        // took several seconds on big runs, and the operating system releases the memory anyway.
        hook << "#if defined(__SANITIZE_ADDRESS__)\n";
        hook << qualifiedClass + " obj;\n";
        hook << "#else\n";
        hook << "auto& obj = *new " + qualifiedClass + "();\n";
        hook << "#endif\n";
    }

    hook << "#if defined(_OPENMP) \n";
    hook << "obj.setNumThreads(opt.getNumJobs());\n";
    // standalone program: keep the evaluation threads on few L3 caches (ThreadPlacement.h)
    hook << "souffle::placement::compactPlacement(opt.getNumJobs() > 0 ? opt.getNumJobs() : "
            "static_cast<std::size_t>(omp_get_max_threads()));\n";
    hook << "\n#endif\n";
    hook << "obj.setNumIOJobs(opt.getNumIOJobs());\n";
    hook << "souffle::exitAfterRun() = true;\n";

    if (glb.config().has("profile")) {
        hook << R"_(souffle::ProfileEventSingleton::instance().makeConfigRecord("", opt.getSourceFileName());)_"
             << '\n';
        hook << R"_(souffle::ProfileEventSingleton::instance().makeConfigRecord("fact-dir", opt.getInputFileDir());)_"
             << '\n';
        hook << R"_(souffle::ProfileEventSingleton::instance().makeConfigRecord("jobs", std::to_string(opt.getNumJobs()));)_"
             << '\n';
        hook << R"_(souffle::ProfileEventSingleton::instance().makeConfigRecord("output-dir", opt.getOutputFileDir());)_"
             << '\n';
        hook << R"_(souffle::ProfileEventSingleton::instance().makeConfigRecord("version", ")_"
             << glb.config().get("version") << R"_(");)_" << '\n';
    }
    hook << "obj.runAll(opt.getInputFileDir(), opt.getOutputFileDir());\n";

    if (glb.config().get("provenance") == "explain") {
        hook << "explain(obj, false);\n";
    } else if (glb.config().get("provenance") == "explore") {
        hook << "explain(obj, true);\n";
    }
    hook << "return 0;\n";
    hook << "} catch(std::exception &e) { souffle::SignalHandler::instance()->error(e.what());}\n";
    hook << "}\n";
    hook << "#endif\n";
}

}  // namespace souffle::synthesiser
