/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file AutoSetLayout.cpp
 *
 ***********************************************************************/

#include "ast/transform/AutoSetLayout.h"
#include "Global.h"
#include "RelationTag.h"
#include "ast/Atom.h"
#include "ast/Clause.h"
#include "ast/Program.h"
#include "ast/Relation.h"
#include "ast/SubsumptiveClause.h"
#include "ast/Variable.h"
#include "ast/analysis/IOType.h"
#include "ast/analysis/SCCGraph.h"
#include "ast/utility/Utils.h"
#include "souffle/utility/MiscUtil.h"
#include "souffle/utility/StreamUtil.h"
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace souffle::ast::transform {

namespace {

/**
 * Relation names whose last verdict in the file is "reject" (lines: setlayout-verdict NAME
 * confirm|reject ...; a run writes a sample line after its first rounds and a final line).
 */
std::set<std::string> readRejected(const std::string& path) {
    std::map<std::string, std::string> last;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream ls(line);
        std::string tag, name, verdict;
        if (ls >> tag >> name >> verdict && tag == "setlayout-verdict") {
            last[name] = verdict;
        }
    }
    std::set<std::string> res;
    for (const auto& [name, verdict] : last) {
        if (verdict == "reject") res.insert(name);
    }
    return res;
}

}  // namespace

bool AutoSetLayoutTransformer::transform(TranslationUnit& translationUnit) {
    Program& program = translationUnit.getProgram();
    auto& sccGraph = translationUnit.getAnalysis<analysis::SCCGraphAnalysis>();
    auto& ioType = translationUnit.getAnalysis<analysis::IOTypeAnalysis>();
    const auto& cfg = translationUnit.global().config();
    const bool adaptive = !cfg.has("auto-setlayout-static");
    // report the choice only when asked for (option, pragma or the debug variable); the
    // default-on adaptive choice is silent
    const bool report = cfg.state("auto-setlayout") == MainConfig::State::set ||
                        cfg.has("auto-setlayout-static") ||
                        std::getenv("SOUFFLE_AUTO_SETLAYOUT_DEBUG") != nullptr;
    std::set<std::string> rejected;
    if (cfg.has("auto-setlayout-verdicts")) {
        rejected = readRejected(cfg.get("auto-setlayout-verdicts"));
    }

    bool changed = false;
    for (std::size_t scc = 0; scc < sccGraph.getNumberOfSCCs(); scc++) {
        if (!sccGraph.isRecursive(scc)) continue;
        const auto& rels = sccGraph.getInternalRelations(scc);
        std::map<std::string, const Relation*> inScc;
        for (const auto* rel : rels) inScc[rel->getQualifiedName().toString()] = rel;

        // payload candidates per relation; relations that cannot be set layout have none
        std::map<std::string, std::set<std::size_t>> payload;
        for (const auto* rel : rels) {
            std::set<std::size_t> all;
            bool candidate = rel->getRepresentation() == RelationRepresentation::DEFAULT &&
                             rel->getArity() >= 2 && rel->getAuxiliaryArity() == 0 &&
                             rel->getFunctionalDependencies().empty() && !ioType.isInput(rel) &&
                             !rel->getIsDeltaDebug().has_value();
            if (candidate) {
                for (std::size_t i = 0; i < rel->getArity(); i++) all.insert(i);
            }
            payload[rel->getQualifiedName().toString()] = all;
        }

        // Each propagation rule (one with a recursive body atom that supplies payload columns)
        // proposes the head columns it copies unchanged from the payload columns of its best
        // recursive atom. A relation takes the proposal most of its propagation rules make
        // (ties: more columns), against the current payloads of the SCC; repeat until stable.
        // Seed rules (no such atom) add elements and do not vote. The choice only affects speed
        // and memory, never results, and a data sample can veto it (verdict file).
        for (int iter = 0; iter < 16; iter++) {
            bool changedP = false;
            std::map<std::string, std::set<std::size_t>> next;
            for (const auto* rel : rels) {
                const auto& P = payload[rel->getQualifiedName().toString()];
                if (P.empty()) {
                    next[rel->getQualifiedName().toString()] = P;
                    continue;
                }
                std::map<std::set<std::size_t>, std::size_t> votes;
                bool subsumptive = false;
                for (const auto* clause : program.getClauses(*rel)) {
                    if (isA<SubsumptiveClause>(clause)) subsumptive = true;
                    const auto headArgs = clause->getHead()->getArguments();
                    std::set<std::size_t> best;
                    for (const auto* lit : clause->getBodyLiterals()) {
                        const auto* atom = as<Atom>(lit);
                        if (atom == nullptr || inScc.count(atom->getQualifiedName().toString()) == 0) continue;
                        const auto& PS = payload[atom->getQualifiedName().toString()];
                        const auto bodyArgs = atom->getArguments();
                        std::set<std::size_t> m;
                        for (std::size_t i : P) {
                            const auto* hv = as<Variable>(headArgs[i]);
                            if (hv == nullptr) continue;
                            for (std::size_t j : PS) {
                                const auto* bv = as<Variable>(bodyArgs[j]);
                                if (bv != nullptr && bv->getName() == hv->getName()) {
                                    m.insert(i);
                                    break;
                                }
                            }
                        }
                        // ties: the lower columns (a deterministic convention; data can veto)
                        if (m.size() > best.size() || (m.size() == best.size() && !m.empty() && m < best)) {
                            best = m;
                        }
                    }
                    if (!best.empty()) votes[best]++;
                }
                std::set<std::size_t> choice;
                std::size_t top = 0;
                for (const auto& [cols, n] : votes) {
                    if (n > top || (n == top && (cols.size() > choice.size() ||
                                                        (cols.size() == choice.size() && cols < choice)))) {
                        choice = cols;
                        top = n;
                    }
                }
                if (subsumptive) choice.clear();
                if (choice != P) {
                    if (std::getenv("SOUFFLE_AUTO_SETLAYOUT_DEBUG") != nullptr) {
                        std::cerr << "auto-setlayout: " << rel->getQualifiedName() << " payload " << join(P, ",")
                                  << " -> " << join(choice, ",") << " (" << top << " of " << votes.size()
                                  << " proposals)\n";
                    }
                    changedP = true;
                }
                next[rel->getQualifiedName().toString()] = choice;
            }
            payload.swap(next);
            if (!changedP) break;
        }

        for (const auto* crel : rels) {
            const auto& P = payload[crel->getQualifiedName().toString()];
            if (P.empty() || P.size() >= crel->getArity()) continue;
            const std::string name = crel->getQualifiedName().toString();
            auto* rel = program.getRelation(crel->getQualifiedName());
            std::vector<std::string> keys;
            std::vector<std::string> pay;
            const auto attrs = rel->getAttributes();
            for (std::size_t i = 0; i < attrs.size(); i++) {
                (P.count(i) ? pay : keys).push_back(attrs[i]->getName());
            }
            if (rejected.count(name) > 0) {
                std::cerr << "auto-setlayout: " << name << " rejected by the verdict file (keys "
                          << join(keys, ", ") << ")\n";
                continue;
            }
            rel->setLayoutKeys(keys);
            if (adaptive) {
                // stays a B-tree; the synthesiser makes it switchable (adaptive set layout) when set
                // layout would replace a second index order, and the run switches it when it grows
                if (report) std::cerr << "auto-setlayout: " << name << " candidate keys (" << join(keys, ", ")
                          << ") payload (" << join(pay, ", ") << ")\n";
            } else {
                rel->setRepresentation(RelationRepresentation::SETLAYOUT);
                if (report) std::cerr << "auto-setlayout: " << name << " keys (" << join(keys, ", ") << ") payload ("
                          << join(pay, ", ") << ")\n";
            }
            changed = true;
        }
    }
    return changed;
}

}  // namespace souffle::ast::transform
