/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2018, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

#pragma once

#include "ram/Relation.h"
#include "ram/analysis/Index.h"
#include "synthesiser/GenDb.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <ostream>
#include <map>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

namespace souffle::synthesiser {

class Relation {
public:
    Relation(const ram::Relation& rel, const ram::analysis::IndexCluster& indexSelection)
            : relation(rel), indexSelection(indexSelection) {}

    virtual ~Relation() = default;

    /** Compute the final list of indices to be used */
    virtual void computeIndices() = 0;

    /** Get arity of relation */
    std::size_t getArity() const {
        return relation.getArity();
    }

    /** Get data structure of relation */
    const std::string& getDataStructure() const {
        return dataStructure;
    }

    /** Get list of indices used for relation,
     * guaranteed that original indices in analysis::MinIndexSelectionStrategy
     * come before any generated indices */
    ram::analysis::OrderCollection getIndices() const {
        return computedIndices;
    }

    std::set<std::size_t> getProvenenceIndexNumbers() const {
        return provenanceIndexNumbers;
    }

    /** Get stored ram::Relation */
    const ram::Relation& getRelation() const {
        return relation;
    }

    /** Print type name */
    virtual std::string getTypeName() = 0;

    /** Helper function to convert attribute types to a single string */
    std::string getTypeAttributeString(const std::vector<std::string>& attributeTypes,
            const std::unordered_set<std::size_t>& attributesUsed) const;

    /** Generate relation type struct */
    virtual void generateTypeStruct(GenDb& db) = 0;

    /**
     * Whether the generated type supports souffle::bulk (BulkInsert.h): plain set semantics
     * and the members BulkIndexCount, BulkMasterIndex and bulkWithIndex().
     */
    virtual bool supportsBulkInsert() const {
        return false;
    }

    /**
     * Names of the relations whose exact lookups may use a read-only membership structure
     * (souffle/datastructure/FrozenSet.h). Filled by the Synthesiser before code generation.
     */
    static std::set<std::string>& frozenLookupNames() {
        static std::set<std::string> names;
        return names;
    }

    /**
     * Adaptive (hybrid) main relations and their set-layout key columns, by relation name. Filled by
     * the Synthesiser before code generation; their @new/@delta relations become followers
     * (DirectRelation::computeHybrid): they load a burst straight into set layout (Hybrid.h).
     */
    static std::map<std::string, std::vector<std::size_t>>& hybridLeaders() {
        static std::map<std::string, std::vector<std::size_t>> names;
        return names;
    }

    /** Whether the generated type has frozenSeal()/frozenDrop() and frozen lookups. */
    virtual bool hasFrozenLookup() const {
        return false;
    }

    /** Factory method to generate a SynthesiserRelation */
    /** Generate the probe memo in B-tree relation contexts (--probe-memo; souffle::enableProbeMemo). */
    static bool& probeMemoCode() {
        static bool on = false;
        return on;
    }

    static Own<Relation> getSynthesiserRelation(
            const ram::Relation& ramRel, const ram::analysis::IndexCluster& indexSelection);

protected:
    /** Ram relation referred to by this */
    const ram::Relation& relation;

    /** Indices used for this relation */
    const ram::analysis::IndexCluster indexSelection;

    /** The data structure used for the relation */
    std::string dataStructure;

    /** The final list of indices used */
    ram::analysis::OrderCollection computedIndices;

    /** The list of indices added for provenance computation */
    std::set<std::size_t> provenanceIndexNumbers;

    /** The number of the master index */
    std::size_t masterIndex = -1;
};

class NullaryRelation : public Relation {
public:
    NullaryRelation(const ram::Relation& ramRel, const ram::analysis::IndexCluster& indexSelection)
            : Relation(ramRel, indexSelection) {}

    void computeIndices() override;
    std::string getTypeName() override;
    void generateTypeStruct(GenDb& db) override;
};

class InfoRelation : public Relation {
public:
    InfoRelation(const ram::Relation& ramRel, const ram::analysis::IndexCluster& indexSelection)
            : Relation(ramRel, indexSelection) {}

    void computeIndices() override;
    std::string getTypeName() override;
    void generateTypeStruct(GenDb& db) override;
};

class DirectRelation : public Relation {
public:
    DirectRelation(const ram::Relation& ramRel, const ram::analysis::IndexCluster& indexSelection,
            bool hasAuxiliary, bool hasProvenance, bool hasErase)
            : Relation(ramRel, indexSelection), hasAuxiliary(hasAuxiliary), hasProvenance(hasProvenance),
              hasErase(hasErase), frozenLookup(computeFrozenLookup()) {}

    void computeIndices() override;
    std::string getTypeNamespace();
    std::string getTypeName() override;
    void generateTypeStruct(GenDb& db) override;

    bool supportsBulkInsert() const override {
        return !hasAuxiliary && !hasProvenance && !hasErase && getArity() > 0;
    }

    bool hasFrozenLookup() const override {
        return frozenLookup;
    }

private:
    /** Plain set semantics, no float column (lookups compare bitwise), and chosen by the Synthesiser. */
    bool computeFrozenLookup() const {
        if (hasAuxiliary || hasProvenance || hasErase || getArity() == 0) {
            return false;
        }
        for (const auto& ty : relation.getAttributeTypes()) {
            if (!ty.empty() && ty[0] == 'f') {
                return false;
            }
        }
        return frozenLookupNames().count(relation.getName()) > 0;
    }

    /**
     * Adaptive set layout (Hybrid.h): the relation has candidate set-layout keys (--auto-setlayout),
     * plain set semantics, at least SOUFFLE_SETLAYOUT_ADAPTIVE_MIN_ORDERS (default 2) B-tree index
     * orders (set layout replaces them all with one structure), and only equality
     * searches (what set layout answers). Decided in computeIndices().
     */
    bool computeHybrid() const;

    const bool hasAuxiliary;
    const bool hasProvenance;
    const bool hasErase;
    const bool frozenLookup;
    bool hybrid = false;
    /** A hybrid @new/@delta relation of an adaptive main relation (follows its leader's layout). */
    bool follower = false;
    /** Set-layout key columns of a hybrid relation (its own, or its leader's for a follower). */
    std::vector<std::size_t> hkeys;

public:
    bool isHybrid() const {
        return hybrid;
    }
    bool isFollower() const {
        return follower;
    }
    /** Name of the leader of a follower (the main relation), else "". */
    static std::string leaderName(const std::string& name);
};

class IndirectRelation : public Relation {
public:
    IndirectRelation(const ram::Relation& ramRel, const ram::analysis::IndexCluster& indexSelection)
            : Relation(ramRel, indexSelection) {}

    void computeIndices() override;
    std::string getTypeNamespace();
    std::string getTypeName() override;
    void generateTypeStruct(GenDb& db) override;
};

class BrieRelation : public Relation {
public:
    BrieRelation(const ram::Relation& ramRel, const ram::analysis::IndexCluster& indexSelection)
            : Relation(ramRel, indexSelection) {}

    void computeIndices() override;
    std::string getTypeNamespace();
    std::string getTypeName() override;
    void generateTypeStruct(GenDb& db) override;
};

/** Set layout: keys -> shared sets of elements (souffle/datastructure/SetLayout.h) */
class SetLayoutRelation : public Relation {
public:
    SetLayoutRelation(const ram::Relation& ramRel, const ram::analysis::IndexCluster& indexSelection)
            : Relation(ramRel, indexSelection) {}

    void computeIndices() override;
    std::string getTypeNamespace();
    std::string getTypeName() override;
    void generateTypeStruct(GenDb& db) override;
};

class EqrelRelation : public Relation {
public:
    EqrelRelation(const ram::Relation& ramRel, const ram::analysis::IndexCluster& indexSelection)
            : Relation(ramRel, indexSelection) {}

    void computeIndices() override;
    std::string getTypeName() override;
    void generateTypeStruct(GenDb& db) override;
};
}  // namespace souffle::synthesiser
