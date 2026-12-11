/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2021, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file ReadStream.h
 *
 ***********************************************************************/

#pragma once

#include "souffle/RamTypes.h"
#include "souffle/RecordTable.h"
#include "souffle/SymbolTable.h"
#include "souffle/datastructure/BulkInsert.h"
#include "souffle/io/IOPool.h"
#include "souffle/io/SerialisationStream.h"
#include "souffle/utility/ContainerUtil.h"
#include "souffle/utility/MiscUtil.h"
#include "souffle/utility/StringUtil.h"
#include "souffle/utility/json11.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <ostream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace souffle {

class ReadStream : public SerialisationStream<false> {
protected:
    ReadStream(
            const std::map<std::string, std::string>& rwOperation, SymbolTable& symTab, RecordTable& recTab)
            : SerialisationStream(symTab, recTab, rwOperation) {}

public:
    template <typename T>
    void readAll(T& relation) {
        IOPool* pool = IOPool::current();
        const bool canBlocks = IOPool::blocksEnabled() && supportsBlocks();
        const bool blocks = pool != nullptr && canBlocks;
        if constexpr (HasBulkInsert<T>::value) {
            if (bulkInput() && relation.empty() && typeAttributes.size() == typename T::t_tuple{}.size()) {
                if (blocks) {
                    readAllBlocksBulk(relation, *pool);
                } else if (canBlocks) {
                    readAllBlocksSerialBulk(relation);
                } else {
                    readAllTuplesBulk(relation, pool);
                }
                return;
            }
        }
        if (blocks) {
            readAllBlocks(relation, *pool);
            return;
        }
        while (const auto next = readNextTuple()) {
            const RamDomain* ramDomain = next.get();
            relation.insert(ramDomain);
        }
    }

protected:
    /** A chunk of the input, parsed by parseBlock() into `rows` tuples of `width` values. */
    struct Block {
        std::string text;              // raw input (text formats)
        std::size_t firstLine = 0;     // number of the first line in `text` (for messages)
        std::vector<RamDomain> data;   // rows * width values, row-major
        std::size_t rows = 0;
        std::shared_ptr<void> payload;  // raw input (other formats)
        std::size_t budgetBytes = 0;    // bytes charged to IOBlockBudget (readAllBlocks)
    };

    /**
     * True if this format can split its input into blocks that are parsed in parallel.
     * Used only when readAll() runs on an IO pool thread (--io-jobs > 1).
     */
    virtual bool supportsBlocks() const {
        return false;
    }

    /** Relations of compiled programs that the partitioned bulk insert supports (BulkInsert.h). */
    template <class T, class = void>
    struct HasBulkInsert : std::false_type {};
    template <class T>
    struct HasBulkInsert<T, std::void_t<decltype(T::BulkIndexCount), typename T::t_tuple>> : std::true_type {};

    /**
     * Bulk input load (default on; SOUFFLE_IO_BULK=0 turns it off): an input relation that is
     * empty when its load starts gets all its tuples in one partitioned bulk insert (sorted key
     * ranges per index, bottom-up B-tree build of the empty master index, see BulkInsert.h)
     * instead of tuple-by-tuple inserts on the reading thread. Parsing, symbol and record
     * encoding and error messages are those of the normal reader. Only relations of compiled
     * programs whose type supports the bulk insert take part. SOUFFLE_IO_BULK_THREADS sets the
     * threads of the insert (default: the IO threads, --io-jobs; 1 without IO threads).
     */
    static bool bulkInput() {
        static const bool on = []() {
            const char* v = std::getenv("SOUFFLE_IO_BULK");
            return v == nullptr || std::string(v) != "0";
        }();
        return on;
    }
    static std::size_t bulkInputThreads(const IOPool* pool) {
        const char* v = std::getenv("SOUFFLE_IO_BULK_THREADS");
        std::size_t k = v != nullptr ? static_cast<std::size_t>(std::strtoull(v, nullptr, 10)) : 0;
        if (k == 0) {
            k = pool != nullptr ? pool->size() : 1;
        }
        return std::max<std::size_t>(k, 1);
    }

    /**
     * Threads of the bulk inserts of all loads together: at most bulkInputThreads(), so that
     * concurrent loads do not each start a full team of threads.
     */
    static std::atomic<std::size_t>& bulkThreadsInUse() {
        static std::atomic<std::size_t> inUse{0};
        return inUse;
    }

    /** Insert the tuples collected in `lanes` into the empty relation (bulk input load). */
    template <typename T, typename Tuple>
    static void bulkInsertLanes(T& relation, bulk::Lanes<Tuple>& lanes, std::size_t budget) {
        std::size_t n = 0;
        for (const auto& l : lanes) {
            n += l.v.size();
        }
        if (n == 0) {
            return;
        }
        if (n < bulk::minParallelTuples()) {
            auto ctx = relation.createContext();
            for (auto& l : lanes) {
                for (const Tuple& x : l.v) {
                    relation.insert(x, ctx);
                }
                std::vector<Tuple>().swap(l.v);
            }
            return;
        }
        // take up to lanes.size() threads from the shared budget (at least one: this thread)
        auto& inUse = bulkThreadsInUse();
        std::size_t want = std::min<std::size_t>(lanes.size(), std::max<std::size_t>(n / 4096, 1));
        std::size_t k = 1;
        std::size_t cur = inUse.load();
        while (true) {
            const std::size_t freeThreads = cur < budget ? budget - cur : 0;
            k = std::max<std::size_t>(1, std::min(want, freeThreads));
            if (inUse.compare_exchange_weak(cur, cur + k)) {
                break;
            }
        }
        if (k < lanes.size()) {
            for (std::size_t i = k; i < lanes.size(); i++) {
                auto& dst = lanes[i % k].v;
                dst.insert(dst.end(), lanes[i].v.begin(), lanes[i].v.end());
                std::vector<Tuple>().swap(lanes[i].v);
            }
            lanes.resize(k);
        }
        try {
            bulk::detail::partitionedInsert(
                    relation, lanes, static_cast<const std::vector<std::vector<Tuple>>*>(nullptr));
        } catch (...) {
            inUse -= k;
            throw;
        }
        inUse -= k;
    }

    /**
     * Insert converted blocks (`parts`) into the empty relation: the threads of the insert copy
     * the parts into their lanes in parallel (each part freed once copied), so no thread copies
     * the whole relation alone; then one partitioned bulk insert (BulkInsert.h).
     */
    template <typename T, typename Tuple>
    static void bulkInsertParts(T& relation, std::vector<std::vector<Tuple>>& parts, std::size_t budget) {
        std::size_t n = 0;
        for (const auto& part : parts) {
            n += part.size();
        }
        if (n == 0) {
            return;
        }
        if (n < bulk::minParallelTuples()) {
            auto ctx = relation.createContext();
            for (auto& part : parts) {
                for (const Tuple& x : part) {
                    relation.insert(x, ctx);
                }
            }
            return;
        }
        auto& inUse = bulkThreadsInUse();
        const std::size_t want = std::min<std::size_t>(budget, std::max<std::size_t>(n / 4096, 1));
        std::size_t k = 1;
        std::size_t cur = inUse.load();
        while (true) {
            const std::size_t freeThreads = cur < budget ? budget - cur : 0;
            k = std::max<std::size_t>(1, std::min(want, freeThreads));
            if (inUse.compare_exchange_weak(cur, cur + k)) {
                break;
            }
        }
        bulk::Lanes<Tuple> lanes(k);
        try {
            // lane i gets parts i, i+k, ...: copied by its own thread, each part freed when copied
            const std::size_t np = parts.size();
#pragma omp parallel for num_threads(static_cast<int>(k)) schedule(static, 1)
            for (std::size_t i = 0; i < k; i++) {
                auto& v = lanes[i].v;
                std::size_t total = 0;
                for (std::size_t j = i; j < np; j += k) {
                    total += parts[j].size();
                }
                v.reserve(total);
                for (std::size_t j = i; j < np; j += k) {
                    v.insert(v.end(), parts[j].begin(), parts[j].end());
                    std::vector<Tuple>().swap(parts[j]);
                }
            }
            bulk::detail::partitionedInsert(
                    relation, lanes, static_cast<const std::vector<std::vector<Tuple>>*>(nullptr));
        } catch (...) {
            inUse -= k;
            throw;
        }
        inUse -= k;
        std::vector<std::vector<Tuple>>().swap(parts);
    }

    /**
     * Bulk load without IO threads for formats with blocks: blocks are read and parsed on this
     * thread in input order (same symbol and record ids as reading tuple by tuple; the block
     * parser of a format may be faster than its tuple reader), then inserted in bulk.
     */
    template <typename T>
    void readAllBlocksSerialBulk(T& relation) {
        using Tuple = typename T::t_tuple;
        const std::size_t width = typeAttributes.size();
        const std::size_t L = bulkInputThreads(nullptr);
        bulk::Lanes<Tuple> lanes(L);
        std::size_t next = 0;
        while (true) {
            Block block;
            if (!nextBlock(block)) {
                break;
            }
            parseBlock(block);
            auto& dst = lanes[next++ % L].v;
            const std::size_t base = dst.size();
            dst.resize(base + block.rows);
            for (std::size_t i = 0; i < block.rows; ++i) {
                const RamDomain* src = block.data.data() + i * width;
                std::copy_n(src, dst[base + i].size(), dst[base + i].begin());
            }
        }
        bulkInsertLanes(relation, lanes, L);
    }

    /**
     * Bulk variant of the tuple-by-tuple loop (no IO threads, or a format without blocks):
     * tuples are read on this thread into lanes of about equal size, then inserted in bulk.
     */
    template <typename T>
    void readAllTuplesBulk(T& relation, const IOPool* pool) {
        using Tuple = typename T::t_tuple;
        const std::size_t L = bulkInputThreads(pool);
        bulk::Lanes<Tuple> lanes(L);
        constexpr std::size_t CHUNK = 1 << 16;
        std::size_t lane = 0;
        std::size_t inLane = 0;
        while (const auto next = readNextTuple()) {
            Tuple t;
            std::copy_n(next.get(), t.size(), t.begin());
            lanes[lane].v.push_back(t);
            if (++inLane == CHUNK) {
                inLane = 0;
                lane = (lane + 1) % L;
            }
        }
        bulkInsertLanes(relation, lanes, L);
    }

    /**
     * Bulk variant of readAllBlocks(): blocks are parsed and converted to tuples in parallel on
     * the IO pool, the reading thread appends them to per-thread lanes, and one partitioned bulk
     * insert fills all indexes. Holds the whole relation in memory once more during the load.
     */
    template <typename T>
    void readAllBlocksBulk(T& relation, IOPool& pool) {
        using Tuple = typename T::t_tuple;
        const std::size_t width = typeAttributes.size();
        const std::size_t maxInFlight = 2 * pool.size() + 2;
        const std::size_t L = bulkInputThreads(&pool);
        struct Conv {
            std::vector<Tuple> rows;
        };
        // converted blocks in input order; the bulk insert copies them into its lanes in parallel
        std::vector<std::vector<Tuple>> parts;
        std::deque<std::tuple<std::shared_ptr<Block>, std::shared_ptr<Conv>, IOPool::TaskPtr>> inFlight;
        auto appendFront = [&]() {
            auto [block, conv, task] = std::move(inFlight.front());
            inFlight.pop_front();
            pool.wait(task);
            if (task->error()) {
                std::rethrow_exception(task->error());
            }
            if (!conv->rows.empty()) {
                parts.push_back(std::move(conv->rows));
            }
        };
        try {
            while (true) {
                auto block = std::make_shared<Block>();
                if (!nextBlock(*block)) {
                    break;
                }
                auto conv = std::make_shared<Conv>();
                auto task = pool.submit(
                        [this, block, conv, width]() {
                            parseBlock(*block);
                            conv->rows.resize(block->rows);
                            for (std::size_t i = 0; i < block->rows; ++i) {
                                const RamDomain* src = block->data.data() + i * width;
                                std::copy_n(src, conv->rows[i].size(), conv->rows[i].begin());
                            }
                            std::vector<RamDomain>().swap(block->data);
                            std::string().swap(block->text);
                        },
                        true);
                inFlight.emplace_back(std::move(block), std::move(conv), std::move(task));
                while (inFlight.size() > maxInFlight) {
                    appendFront();
                }
            }
            while (!inFlight.empty()) {
                appendFront();
            }
        } catch (...) {
            for (auto& entry : inFlight) {
                pool.wait(std::get<2>(entry));
            }
            throw;
        }
        bulkInsertParts(relation, parts, L);
    }

    /** SOUFFLE_IO_INSERT=parallel: block tasks insert their own tuples (see readAllBlocks()). */
    static bool parallelInsert() {
        static const bool parallel = []() {
            const char* v = std::getenv("SOUFFLE_IO_INSERT");
            return v != nullptr && std::string(v) == "parallel";
        }();
        return parallel;
    }

    /** Read the next block of input on the reading thread; false at end of input. */
    virtual bool nextBlock(Block& /* block */) {
        return false;
    }

    /** Parse a block. Called concurrently for different blocks; must not change the stream. */
    virtual void parseBlock(Block& /* block */) const {}

    /**
     * Read blocks on this thread, parse them on the IO pool in parallel and insert
     * their tuples in input order (or concurrently with SOUFFLE_IO_INSERT=parallel):
     * the relation gets the same tuples as with tuple-by-tuple reading.
     */
    template <typename T>
    void readAllBlocks(T& relation, IOPool& pool) {
        const std::size_t width = typeAttributes.size();
        const std::size_t maxInFlight = 2 * pool.size() + 2;
        // Tuples are inserted on this thread, in input order. SOUFFLE_IO_INSERT=parallel
        // lets each block task insert its own tuples (relations allow concurrent insertion,
        // as in parallel evaluation); it did not speed up loading (insertion is a small
        // part of it) and the B-tree's optimistic locking shows up under ThreadSanitizer.
        const bool insertInTasks = parallelInsert();
        std::deque<std::pair<std::shared_ptr<Block>, IOPool::TaskPtr>> inFlight;
        // shared limit of bytes in flight over all loads and stores (see IOBlockBudget)
        IOBlockBudget& budget = IOBlockBudget::instance();
        const std::size_t budgetLimit = IOBlockBudget::limit();
        auto releaseBudget = [&budget](Block& block) {
            if (block.budgetBytes > 0) {
                budget.release(block.budgetBytes);
                block.budgetBytes = 0;
            }
        };
        auto insertRows = [&relation, width](Block& block) {
            for (std::size_t i = 0; i < block.rows; ++i) {
                const RamDomain* ramDomain = block.data.data() + i * width;
                relation.insert(ramDomain);
            }
            std::vector<RamDomain>().swap(block.data);
        };
        auto insertFront = [&]() {
            auto [block, task] = std::move(inFlight.front());
            inFlight.pop_front();
            pool.wait(task);
            if (task->error()) {
                std::rethrow_exception(task->error());
            }
            if (!insertInTasks) {
                insertRows(*block);
            }
            releaseBudget(*block);
        };
        try {
            while (true) {
                auto block = std::make_shared<Block>();
                if (!nextBlock(*block)) {
                    break;
                }
                if (budgetLimit > 0) {
                    // the input text and the parsed values (at most two per character)
                    const std::size_t n = std::max<std::size_t>(3 * block->text.size(), 1);
                    // over the shared limit: finish this load's own oldest blocks first
                    while (inFlight.size() >= IOBlockBudget::OWN && !budget.tryAcquire(budgetLimit, n)) {
                        insertFront();
                    }
                    if (inFlight.size() >= IOBlockBudget::OWN) {
                        block->budgetBytes = n;
                    }
                }
                auto task = pool.submit(
                        [this, block, insertInTasks, &insertRows]() {
                            parseBlock(*block);
                            if (insertInTasks) {
                                insertRows(*block);
                            }
                        },
                        true);
                inFlight.emplace_back(std::move(block), std::move(task));
                while (inFlight.size() > maxInFlight) {
                    insertFront();
                }
            }
            while (!inFlight.empty()) {
                insertFront();
            }
        } catch (...) {
            // block tasks refer to this stream: wait for them before unwinding
            for (auto& entry : inFlight) {
                pool.wait(entry.second);
                releaseBudget(*entry.first);
            }
            throw;
        }
    }

    /**
     * Read a record from a string.
     *
     * @param source - string containing a record
     * @param recordTypeName - record type.
     * @parem pos - start parsing from this position.
     * @param consumed - if not nullptr: number of characters read.
     *
     */
    RamDomain readRecord(const std::string& source, const std::string& recordTypeName, std::size_t pos = 0,
            std::size_t* charactersRead = nullptr) {
        const std::size_t initial_position = pos;

        // Check if record type information are present
        auto&& recordInfo = types["records"][recordTypeName];
        if (recordInfo.is_null()) {
            throw std::invalid_argument("Missing record type information: " + recordTypeName);
        }

        // Handle nil case
        consumeWhiteSpace(source, pos);
        if (source.substr(pos, 3) == "nil") {
            if (charactersRead != nullptr) {
                *charactersRead = 3;
            }
            return 0;
        }

        auto&& recordTypes = recordInfo["types"];
        const std::size_t recordArity = recordInfo["arity"].long_value();

        std::vector<RamDomain> recordValues(recordArity);

        consumeChar(source, '[', pos);

        for (std::size_t i = 0; i < recordArity; ++i) {
            const std::string& recordType = recordTypes[i].string_value();
            std::size_t consumed = 0;

            if (i > 0) {
                consumeChar(source, ',', pos);
            }
            consumeWhiteSpace(source, pos);
            switch (recordType[0]) {
                case 's': {
                    recordValues[i] = symbolTable.encode(readSymbol(source, ",]", pos, &consumed));
                    break;
                }
                case 'i': {
                    recordValues[i] = RamSignedFromString(source.substr(pos), &consumed);
                    break;
                }
                case 'u': {
                    recordValues[i] = ramBitCast(RamUnsignedFromString(source.substr(pos), &consumed));
                    break;
                }
                case 'f': {
                    recordValues[i] = ramBitCast(RamFloatFromString(source.substr(pos), &consumed));
                    break;
                }
                case 'r': {
                    recordValues[i] = readRecord(source, recordType, pos, &consumed);
                    break;
                }
                case '+': {
                    recordValues[i] = readADT(source, recordType, pos, &consumed);
                    break;
                }
                default: fatal("Invalid type attribute");
            }
            pos += consumed;
        }
        consumeChar(source, ']', pos);

        if (charactersRead != nullptr) {
            *charactersRead = pos - initial_position;
        }

        return recordTable.pack(recordValues.data(), recordValues.size());
    }

    RamDomain readADT(const std::string& source, const std::string& adtName, std::size_t pos = 0,
            std::size_t* charactersRead = nullptr) {
        const std::size_t initial_position = pos;

        // Branch will are encoded as one of the:
        // [branchIdx, [branchValues...]]
        // [branchIdx, branchValue]
        // branchIdx
        RamDomain branchIdx = -1;

        auto&& adtInfo = types["ADTs"][adtName];
        const auto& branches = adtInfo["branches"];

        if (adtInfo.is_null() || !branches.is_array()) {
            throw std::invalid_argument("Missing ADT information: " + adtName);
        }

        // Consume initial character
        consumeChar(source, '$', pos);
        std::string constructor = readQualifiedName(source, pos);

        json11::Json branchInfo = [&]() -> json11::Json {
            for (auto branch : branches.array_items()) {
                ++branchIdx;

                if (branch["name"].string_value() == constructor) {
                    return branch;
                }
            }

            throw std::invalid_argument("Missing branch information: " + constructor);
        }();

        assert(branchInfo["types"].is_array());
        auto branchTypes = branchInfo["types"].array_items();

        // Handle a branch without arguments.
        if (branchTypes.empty()) {
            if (charactersRead != nullptr) {
                *charactersRead = pos - initial_position;
            }

            if (adtInfo["enum"].bool_value()) {
                return branchIdx;
            }

            RamDomain emptyArgs = recordTable.pack(toVector<RamDomain>().data(), 0);
            const RamDomain record[] = {branchIdx, emptyArgs};
            return recordTable.pack(record, 2);
        }

        consumeChar(source, '(', pos);

        std::vector<RamDomain> branchArgs(branchTypes.size());

        for (std::size_t i = 0; i < branchTypes.size(); ++i) {
            auto argType = branchTypes[i].string_value();
            assert(!argType.empty());

            std::size_t consumed = 0;

            if (i > 0) {
                consumeChar(source, ',', pos);
            }
            consumeWhiteSpace(source, pos);

            switch (argType[0]) {
                case 's': {
                    branchArgs[i] = symbolTable.encode(readSymbol(source, ",)", pos, &consumed));
                    break;
                }
                case 'i': {
                    branchArgs[i] = RamSignedFromString(source.substr(pos), &consumed);
                    break;
                }
                case 'u': {
                    branchArgs[i] = ramBitCast(RamUnsignedFromString(source.substr(pos), &consumed));
                    break;
                }
                case 'f': {
                    branchArgs[i] = ramBitCast(RamFloatFromString(source.substr(pos), &consumed));
                    break;
                }
                case 'r': {
                    branchArgs[i] = readRecord(source, argType, pos, &consumed);
                    break;
                }
                case '+': {
                    branchArgs[i] = readADT(source, argType, pos, &consumed);
                    break;
                }
                default: fatal("Invalid type attribute");
            }
            pos += consumed;
        }

        consumeChar(source, ')', pos);

        if (charactersRead != nullptr) {
            *charactersRead = pos - initial_position;
        }

        // Store branch either as [branch_id, [arguments]] or [branch_id, argument].
        RamDomain branchValue = [&]() -> RamDomain {
            if (branchArgs.size() != 1) {
                return recordTable.pack(branchArgs.data(), branchArgs.size());
            } else {
                return branchArgs[0];
            }
        }();

        RamDomain rec[2] = {branchIdx, branchValue};
        return recordTable.pack(rec, 2);
    }

    /**
     * Read the next alphanumeric + ('_', '?') sequence (corresponding to IDENT).
     * Consume preceding whitespace.
     * TODO (darth_tytus): use std::string_view?
     */
    std::string readQualifiedName(const std::string& source, std::size_t& pos) {
        consumeWhiteSpace(source, pos);
        if (pos >= source.length()) {
            throw std::invalid_argument("Unexpected end of input");
        }

        const std::size_t bgn = pos;
        while (pos < source.length()) {
            unsigned char ch = static_cast<unsigned char>(source[pos]);
            bool valid = std::isalnum(ch) || ch == '_' || ch == '?' || ch == '.';
            if (!valid) break;
            ++pos;
        }

        return source.substr(bgn, pos - bgn);
    }

    std::string readUntil(const std::string& source, const std::string& stopChars, const std::size_t pos,
            std::size_t* charactersRead) {
        std::size_t endOfSymbol = source.find_first_of(stopChars, pos);

        if (endOfSymbol == std::string::npos) {
            throw std::invalid_argument("Unexpected end of input");
        }

        *charactersRead = endOfSymbol - pos;

        return source.substr(pos, *charactersRead);
    }

    std::string readQuotedSymbol(const std::string& source, std::size_t pos, std::size_t* charactersRead) {
        const std::size_t start = pos;
        const std::size_t end = source.length();

        const char quoteMark = source[pos];
        ++pos;

        const std::size_t startOfSymbol = pos;
        std::size_t endOfSymbol = std::string::npos;
        bool hasEscaped = false;

        bool escaped = false;
        while (pos < end) {
            if (escaped) {
                hasEscaped = true;
                escaped = false;
                ++pos;
                continue;
            }

            const char c = source[pos];
            if (c == quoteMark) {
                endOfSymbol = pos;
                ++pos;
                break;
            }
            if (c == '\\') {
                escaped = true;
            }
            ++pos;
        }

        if (endOfSymbol == std::string::npos) {
            throw std::invalid_argument("Unexpected end of input");
        }

        *charactersRead = pos - start;

        std::size_t lengthOfSymbol = endOfSymbol - startOfSymbol;

        // fast handling of symbol without escape sequence
        if (!hasEscaped) {
            return source.substr(startOfSymbol, lengthOfSymbol);
        } else {
            // slow handling of symbol with escape sequence
            std::string symbol;
            symbol.reserve(lengthOfSymbol);
            bool escaped = false;
            for (std::size_t pos = startOfSymbol; pos < endOfSymbol; ++pos) {
                char ch = source[pos];
                if (escaped || ch != '\\') {
                    symbol.push_back(ch);
                    escaped = false;
                } else {
                    escaped = true;
                }
            }
            return symbol;
        }
    }

    /**
     * Read the next symbol.
     * It is either a double-quoted symbol with backslash-escaped chars, or the
     * longuest sequence that do not contains any of the given stopChars.
     * */
    std::string readSymbol(const std::string& source, const std::string& stopChars, const std::size_t pos,
            std::size_t* charactersRead) {
        if (source[pos] == '"') {
            return readQuotedSymbol(source, pos, charactersRead);
        } else {
            return readUntil(source, stopChars, pos, charactersRead);
        }
    }

    /**
     * Read past given character, consuming any preceding whitespace.
     */
    void consumeChar(const std::string& str, char c, std::size_t& pos) {
        consumeWhiteSpace(str, pos);
        if (pos >= str.length()) {
            throw std::invalid_argument("Unexpected end of input");
        }
        if (str[pos] != c) {
            std::stringstream error;
            error << "Expected: \'" << c << "\', got: " << str[pos];
            throw std::invalid_argument(error.str());
        }
        ++pos;
    }

    /**
     * Advance position in the string until first non-whitespace character.
     */
    void consumeWhiteSpace(const std::string& str, std::size_t& pos) {
        while (pos < str.length() && std::isspace(static_cast<unsigned char>(str[pos]))) {
            ++pos;
        }
    }

    virtual Own<RamDomain[]> readNextTuple() = 0;
};

class ReadStreamFactory {
public:
    virtual Own<ReadStream> getReader(
            const std::map<std::string, std::string>&, SymbolTable&, RecordTable&) = 0;
    virtual const std::string& getName() const = 0;
    virtual ~ReadStreamFactory() = default;
};

} /* namespace souffle */
