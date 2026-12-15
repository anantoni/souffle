/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2022, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/**
 * @file SymbolTableImpl.h
 *
 * SymbolTable definition
 */

#pragma once

#include "souffle/SymbolTable.h"
#include "souffle/datastructure/ConcurrentFlyweight.h"
#include "souffle/utility/MiscUtil.h"
#include "souffle/utility/ParallelUtil.h"
#include "souffle/utility/StreamUtil.h"

#include <algorithm>
#include <cstdlib>
#include <deque>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace souffle {

/**
 * @class SymbolTableImpl
 *
 * Implementation of the symbol table.
 */
class SymbolTableImpl : public SymbolTable, protected FlyweightImpl<std::string> {
private:
    using Base = FlyweightImpl<std::string>;

public:
    class IteratorImpl : public SymbolTableIteratorInterface, private Base::iterator {
    public:
        IteratorImpl(Base::iterator&& it) : Base::iterator(it) {}

        IteratorImpl(const Base::iterator& it) : Base::iterator(it) {}

        const std::pair<const std::string, const std::size_t>& get() const {
            return **this;
        }

        bool equals(const SymbolTableIteratorInterface& other) {
            return (*this) == static_cast<const IteratorImpl&>(other);
        }

        SymbolTableIteratorInterface& incr() {
            ++(*this);
            return *this;
        }

        std::unique_ptr<SymbolTableIteratorInterface> copy() const {
            return std::make_unique<IteratorImpl>(*this);
        }
    };

    using iterator = SymbolTable::Iterator;

    /** @brief Construct a symbol table with the given number of concurrent access lanes. */
    SymbolTableImpl(const std::size_t LaneCount = 1) : Base(LaneCount) {}

    /** @brief Construct a symbol table with the given initial symbols. */
    SymbolTableImpl(std::initializer_list<std::string> symbols) : Base(1, symbols.size()) {
        for (const auto& symbol : symbols) {
            findOrInsert(symbol);
        }
    }

    /** @brief Construct a symbol table with the given number of concurrent access lanes and initial symbols.
     */
    SymbolTableImpl(const std::size_t LaneCount, std::initializer_list<std::string> symbols)
            : Base(LaneCount, symbols.size()) {
        for (const auto& symbol : symbols) {
            findOrInsert(symbol);
        }
    }

    /**
     * @brief Set the number of concurrent access lanes.
     * This function is not thread-safe, do not call when other threads are using the datastructure.
     */
    void setNumLanes(const std::size_t NumLanes) {
        Base::setNumLanes(NumLanes);
    }

    /**
     * @brief Make room for at least the given number of symbols, so that the table does
     * not grow (and block concurrent users) while they are inserted.
     * This function is not thread-safe, do not call when other threads are using the datastructure.
     */
    void reserve(const std::size_t Count) {
        Base::reserve(Count);
    }

    /**
     * @brief Reserve `Count` consecutive symbol indices for insertAt(); return the first.
     * This function is not thread-safe, do not call when other threads are using the datastructure.
     */
    std::size_t reserveIndices(const std::size_t Count) {
        return Base::reserveIndices(Count);
    }

    /**
     * @brief Insert a symbol that is not in the table at an index from reserveIndices().
     * Concurrent calls must use different symbols and indices.
     */
    void insertAt(const std::size_t Index, const std::string& symbol) {
        Base::insertAt(Index, symbol);
    }

    /** Hash of a symbol as the table computes it (for the *Hashed functions). */
    static std::size_t hashOf(std::string_view symbol) {
        return std::hash<std::string_view>()(symbol);
    }

    /**
     * @brief insertAt() of a symbol not in the table, with hash = hashOf(symbol), for bulk
     * inserts: call noteInserted() with the number of inserted symbols when all are done.
     * Concurrent calls must use different symbols and indices.
     */
    bool insertAtHashed(const std::size_t Index, const std::size_t hash, std::string_view symbol) {
        return Base::insertAtHashed(Index, hash, symbol);
    }

    /** @brief Count the symbols inserted by insertAtHashed(). Not thread-safe. */
    void noteInserted(const std::size_t Count) {
        Base::addInserted(Count);
    }

    /** @brief weakContains() with hash = hashOf(symbol). */
    bool weakContainsHashed(const std::size_t hash, std::string_view symbol) const {
        return Base::weakContainsHashed(hash, symbol);
    }

    iterator begin() const override {
        return SymbolTable::Iterator(std::make_unique<IteratorImpl>(Base::begin()));
    }

    iterator end() const override {
        return SymbolTable::Iterator(std::make_unique<IteratorImpl>(Base::end()));
    }

    bool weakContains(const std::string& symbol) const override {
        return Base::weakContains(symbol);
    }

    RamDomain encode(const std::string& symbol) override {
        return Base::findOrInsert(symbol).first;
    }

    const std::string& decode(const RamDomain index) const override {
        return Base::fetch(index);
    }

    RamDomain unsafeEncode(const std::string& symbol) override {
        return encode(symbol);
    }

    const std::string& unsafeDecode(const RamDomain index) const override {
        return decode(index);
    }

    std::pair<RamDomain, bool> findOrInsert(const std::string& symbol) override {
        auto Res = Base::findOrInsert(symbol);
        return std::make_pair(static_cast<RamDomain>(Res.first), Res.second);
    }
};

}  // namespace souffle
