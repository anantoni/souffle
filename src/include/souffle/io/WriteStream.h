/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2021, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file WriteStream.h
 *
 ***********************************************************************/

#pragma once

#include "souffle/RamTypes.h"
#include "souffle/RecordTable.h"
#include "souffle/SymbolTable.h"
#include "souffle/io/IOPool.h"
#include "souffle/io/SerialisationStream.h"
#include "souffle/utility/MiscUtil.h"
#include "souffle/utility/json11.h"
#include <cassert>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <thread>
#include <cstddef>
#include <deque>
#include <iomanip>
#include <map>
#include <memory>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

namespace souffle {

using json11::Json;

class WriteStream : public SerialisationStream<true> {
public:
    WriteStream(const std::map<std::string, std::string>& rwOperation, const SymbolTable& symbolTable,
            const RecordTable& recordTable)
            : SerialisationStream(symbolTable, recordTable, rwOperation),
              summary(rwOperation.at("IO") == "stdoutprintsize") {}

    template <typename T>
    void writeAll(const T& relation) {
        if (summary) {
            return writeSize(relation.size());
        }
        if (arity == 0) {
            if (relation.begin() != relation.end()) {
                writeNullary();
            }
            finish();
            return;
        }
        if (IOPool* pool = IOPool::current(); pool != nullptr && IOPool::blocksEnabled() && blockRows() > 0) {
            writeAllBlocks(relation, *pool);
            finish();
            return;
        }
        for (const auto& current : relation) {
            writeNext(current);
        }
        finish();
    }

    template <typename T>
    void writeSize(const T& relation) {
        writeSize(relation.size());
    }

protected:
    const bool summary;

    /** A block of consecutive tuples, formatted by formatBlock() and written by writeBlock(). */
    struct Block {
        std::vector<RamDomain> data;  // rows * arity values, row-major
        std::size_t rows = 0;
        std::string text;               // formatted output (text formats)
        std::shared_ptr<void> payload;  // formatted output (other formats)
    };

    /**
     * Rows per block when this format can format blocks in parallel, 0 otherwise.
     * Used only when writeAll() runs on an IO pool thread (--io-jobs > 1).
     */
    virtual std::size_t blockRows() const {
        return 0;
    }

    /** Format a block. Called concurrently for different blocks; must not change the stream. */
    virtual void formatBlock(Block& /* block */) const {}

    /** Write a formatted block. Called for each block in tuple order, on the writing thread. */
    virtual void writeBlock(Block& /* block */) {}

    /**
     * Copy the relation into blocks, format the blocks on the IO pool in parallel and
     * write them in order: the output is the same as writing tuple by tuple.
     *
     * Three stages run at once: this thread copies tuples into blocks, pool workers
     * format them, and a writer thread writes the formatted blocks in order. The writer
     * is not a pool worker, so it never stops writing to help with formatting: for a big
     * relation, writing one file is the bottleneck.
     */
    template <typename T>
    void writeAllBlocks(const T& relation, IOPool& pool) {
        const std::size_t rowsPerBlock = blockRows();
        const std::size_t maxInFlight = 2 * pool.size() + 2;
        using Entry = std::pair<std::shared_ptr<Block>, IOPool::TaskPtr>;
        std::deque<Entry> inFlight;
        std::mutex mutex;
        std::condition_variable changed;
        bool producerDone = false;
        bool writerFailed = false;
        std::exception_ptr writerError;

        std::thread writer([&]() {
            try {
                while (true) {
                    Entry entry;
                    {
                        std::unique_lock<std::mutex> lock(mutex);
                        changed.wait(lock, [&] { return !inFlight.empty() || producerDone; });
                        if (inFlight.empty()) {
                            return;
                        }
                        entry = inFlight.front();
                    }
                    pool.wait(entry.second);
                    if (entry.second->error()) {
                        std::rethrow_exception(entry.second->error());
                    }
                    writeBlock(*entry.first);
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        inFlight.pop_front();
                    }
                    changed.notify_all();
                }
            } catch (...) {
                std::lock_guard<std::mutex> lock(mutex);
                writerError = std::current_exception();
                writerFailed = true;
                changed.notify_all();
            }
        });

        auto newBlock = [&]() {
            auto block = std::make_shared<Block>();
            block->data.reserve(rowsPerBlock * arity);
            return block;
        };
        // Wait for the format tasks of the queued blocks. pool.wait() runs urgent (format) tasks
        // while it waits; this thread may be a pool worker, and if every worker only slept here
        // nobody would format and the writer would wait forever.
        auto helpFormat = [&]() {
            std::vector<IOPool::TaskPtr> tasks;
            {
                std::lock_guard<std::mutex> lock(mutex);
                for (const auto& entry : inFlight) {
                    tasks.push_back(entry.second);
                }
            }
            for (const auto& task : tasks) {
                pool.wait(task);
            }
        };
        // queue a block for formatting and writing; false if the writer has failed
        auto submit = [&](std::shared_ptr<Block> block) {
            auto task = pool.submit([this, block]() { formatBlock(*block); }, true);
            {
                std::lock_guard<std::mutex> lock(mutex);
                inFlight.emplace_back(std::move(block), std::move(task));
            }
            changed.notify_all();
            while (true) {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (inFlight.size() <= maxInFlight || writerFailed) {
                        return !writerFailed;
                    }
                }
                // all queued blocks formatted: the writer can always make progress now
                helpFormat();
                std::unique_lock<std::mutex> lock(mutex);
                changed.wait(lock, [&] { return inFlight.size() <= maxInFlight || writerFailed; });
                return !writerFailed;
            }
        };
        std::exception_ptr producerError;
        try {
            auto block = newBlock();
            bool ok = true;
            for (const auto& current : relation) {
                const RamDomain* tuple = tupleData(current);
                block->data.insert(block->data.end(), tuple, tuple + arity);
                if (++block->rows == rowsPerBlock) {
                    ok = submit(std::move(block));
                    if (!ok) {
                        break;
                    }
                    block = newBlock();
                }
            }
            if (ok && block->rows > 0) {
                submit(std::move(block));
            }
        } catch (...) {
            producerError = std::current_exception();
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            producerDone = true;
        }
        changed.notify_all();
        if (producerError || writerFailed) {
            // let the writer stop at once; block tasks refer to this stream: wait for them
            std::lock_guard<std::mutex> lock(mutex);
            writerFailed = true;
        }
        helpFormat();
        writer.join();
        for (auto& entry : inFlight) {
            pool.wait(entry.second);
        }
        if (writerError) {
            std::rethrow_exception(writerError);
        }
        if (producerError) {
            std::rethrow_exception(producerError);
        }
    }

    template <typename Tuple>
    static const RamDomain* tupleData(const Tuple& tuple) {
        using tcb::make_span;
        return make_span(tuple).data();
    }
    static const RamDomain* tupleData(const RamDomain* tuple) {
        return tuple;
    }

    virtual void writeNullary() = 0;
    virtual void writeNextTuple(const RamDomain* tuple) = 0;
    /** Called once after the last tuple; formats that buffer output flush here so errors can be thrown. */
    virtual void finish() {}
    virtual void writeSize(std::size_t) {
        fatal("attempting to print size of a write operation");
    }

    template <typename Tuple>
    void writeNext(const Tuple tuple) {
        using tcb::make_span;
        writeNextTuple(make_span(tuple).data());
    }

    virtual void outputSymbol(std::ostream& destination, const std::string& value) {
        destination << value;
    }

    void outputRecord(std::ostream& destination, const RamDomain value, const std::string& name) {
        auto&& recordInfo = types["records"][name];

        // Check if record type information are present
        assert(!recordInfo.is_null() && "Missing record type information");

        // Check for nil
        if (value == 0) {
            destination << "nil";
            return;
        }

        auto&& recordTypes = recordInfo["types"];
        const std::size_t recordArity = recordInfo["arity"].long_value();

        const RamDomain* tuplePtr = recordTable.unpack(value, recordArity);

        destination << "[";

        // print record's elements
        for (std::size_t i = 0; i < recordArity; ++i) {
            if (i > 0) {
                destination << ", ";
            }

            const std::string& recordType = recordTypes[i].string_value();
            const RamDomain recordValue = tuplePtr[i];

            switch (recordType[0]) {
                case 'i': destination << recordValue; break;
                case 'f': destination << ramBitCast<RamFloat>(recordValue); break;
                case 'u': destination << ramBitCast<RamUnsigned>(recordValue); break;
                case 's': outputSymbol(destination, symbolTable.decode(recordValue)); break;
                case 'r': outputRecord(destination, recordValue, recordType); break;
                case '+': outputADT(destination, recordValue, recordType); break;
                default: fatal("Unsupported type attribute: `%c`", recordType[0]);
            }
        }
        destination << "]";
    }

    void outputADT(std::ostream& destination, const RamDomain value, const std::string& name) {
        auto&& adtInfo = types["ADTs"][name];

        assert(!adtInfo.is_null() && "Missing adt type information");
        assert(adtInfo["arity"].long_value() > 0);

        // adt is encoded in one of three possible ways:
        // [branchID, [branch_args]] when |branch_args| != 1
        // [branchID, arg] when a branch takes a single argument.
        // branchID when ADT is an enumeration.
        bool isEnum = adtInfo["enum"].bool_value();

        RamDomain branchId = value;
        const RamDomain* branchArgs = nullptr;
        json11::Json branchInfo;
        json11::Json::array branchTypes;

        if (!isEnum) {
            const RamDomain* tuplePtr = recordTable.unpack(value, 2);

            branchId = tuplePtr[0];
            branchInfo = adtInfo["branches"][branchId];
            branchTypes = branchInfo["types"].array_items();

            // Prepare branch's arguments for output.
            branchArgs = [&]() -> const RamDomain* {
                if (branchTypes.size() > 1) {
                    return recordTable.unpack(tuplePtr[1], branchTypes.size());
                } else {
                    return &tuplePtr[1];
                }
            }();
        } else {
            branchInfo = adtInfo["branches"][branchId];
            branchTypes = branchInfo["types"].array_items();
        }

        destination << "$" << branchInfo["name"].string_value();

        if (branchTypes.size() > 0) {
            destination << "(";
        }

        // Print arguments
        for (std::size_t i = 0; i < branchTypes.size(); ++i) {
            if (i > 0) {
                destination << ", ";
            }

            auto argType = branchTypes[i].string_value();
            switch (argType[0]) {
                case 'i': destination << branchArgs[i]; break;
                case 'f': destination << ramBitCast<RamFloat>(branchArgs[i]); break;
                case 'u': destination << ramBitCast<RamUnsigned>(branchArgs[i]); break;
                case 's': outputSymbol(destination, symbolTable.decode(branchArgs[i])); break;
                case 'r': outputRecord(destination, branchArgs[i], argType); break;
                case '+': outputADT(destination, branchArgs[i], argType); break;
                default: fatal("Unsupported type attribute: `%c`", argType[0]);
            }
        }

        if (branchTypes.size() > 0) {
            destination << ")";
        }
    }
};

class WriteStreamFactory {
public:
    virtual Own<WriteStream> getWriter(const std::map<std::string, std::string>& rwOperation,
            const SymbolTable& symbolTable, const RecordTable& recordTable) = 0;

    virtual const std::string& getName() const = 0;
    virtual ~WriteStreamFactory() = default;
};

template <>
inline void WriteStream::writeNext(const RamDomain* tuple) {
    writeNextTuple(tuple);
}

} /* namespace souffle */
