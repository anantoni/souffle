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
#include "souffle/utility/RoundTeam.h"
#include "souffle/utility/json11.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <type_traits>
#ifdef _OPENMP
#include <omp.h>
#endif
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
              summary(rwOperation.at("IO") == "stdoutprintsize"),
              statsName(rwOperation.count("name") > 0 ? rwOperation.at("name") : std::string()) {}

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
        if (IOPool::blocksEnabled() && blockRows() > 0 && serialBlocks()) {
            writeAllBlocksSerial(relation);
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

    /*
     * Streaming: the tuples of a relation handed over in several parts while it is still being
     * computed (each part, for example a round's new tuples, is copied at once), formatted on
     * the IO pool and written in order by a writer thread. Used by AsyncIO::streamBegin().
     */

    /** Env SOUFFLE_STREAM_JOIN=1: copy a streamed part per chunk and join the short blocks after (old way). */
    static bool joinAfterCopy() {
        static const bool v = [] {
            const char* e = std::getenv("SOUFFLE_STREAM_JOIN");
            return e != nullptr && std::string(e) == "1";
        }();
        return v;
    }

    /** True if this stream can be written in parts (a block format, not a size summary). */
    bool streamable() const {
        return !summary && arity > 0 && blockRows() > 0;
    }

    /** Start streaming; blocks are formatted on `pool`. */
    void streamStart(IOPool& pool) {
        stream = std::make_unique<StreamState>();
        stream->pool = &pool;
        stream->window = streamWindow();
        stream->closeWindow = 2 * pool.size() + 2;
        stream->started = StatsClock::now();
        stream->writer = std::thread([this]() {
            // not on the (possibly pinned) evaluation thread that started the stream
            souffle::placement::restoreProcessMask();
            IOPool::lowerThreadPriority();
            streamWriterLoop();
        });
    }

    /**
     * Copy all tuples of `relation` now (in parallel with OpenMP over its partition when it is
     * big) and queue them to be written after the parts before them.
     */
    template <typename T>
    void streamRelation(const T& relation) {
        StreamState& st = *stream;
        const auto t0 = StatsClock::now();
        const std::size_t rowsPerBlock = blockRows();
        std::vector<std::shared_ptr<Block>> parts;
        auto copyRange = [&](const auto& range, std::vector<std::shared_ptr<Block>>& out) {
            std::shared_ptr<Block> block;
            for (const auto& tuple : range) {
                if (!block) {
                    block = std::make_shared<Block>();
                }
                const RamDomain* data = tupleData(tuple);
                block->data.insert(block->data.end(), data, data + arity);
                if (++block->rows == rowsPerBlock) {
                    out.push_back(std::move(block));
                    block.reset();
                }
            }
            if (block) {
                out.push_back(std::move(block));
            }
        };
        bool done = false;
        if constexpr (HasPartition<T>::value) {
#ifdef _OPENMP
            auto chunks = relation.partition();
            // groups of neighbouring chunks, each copied by one thread into full blocks (a partial
            // block carries over from one chunk to the next), about four blocks per group, so only
            // the last block of a group can be short and the join below copies little. Joining the
            // short blocks of every chunk copied most of a round's tuples a second time, on this
            // thread alone while the team waited (spring-2objH, 64 threads: about 0.5 s); one group
            // per chunk with no join made many small blocks (a format and a write each). Env
            // SOUFFLE_STREAM_JOIN=1: one group per chunk, as before.
            std::size_t G = chunks.size();
            if (!joinAfterCopy()) {
                std::size_t n = 0;
                if constexpr (HasSize<T>::value) {
                    n = static_cast<std::size_t>(relation.size());
                }
                const std::size_t team = static_cast<std::size_t>(std::max(1, souffle::roundTeam()));
                G = std::min(chunks.size(), std::min(2 * team, n / (4 * std::max<std::size_t>(1, rowsPerBlock))));
            }
            if (G >= (joinAfterCopy() ? 4 : 2) && omp_get_max_threads() > 1 && !omp_in_parallel()) {
                std::vector<std::vector<std::shared_ptr<Block>>> groupBlocks(G);
                // the team of the current round: a team of another size makes libgomp end and
                // start threads, here and again at the next region of the round (RoundTeam.h)
#pragma omp parallel for schedule(dynamic, 1) num_threads(souffle::roundTeam())
                for (std::size_t g = 0; g < G; ++g) {
                    const std::size_t lo = g * chunks.size() / G;
                    const std::size_t hi = (g + 1) * chunks.size() / G;
                    auto& out = groupBlocks[g];
                    std::shared_ptr<Block> block;
                    for (std::size_t c = lo; c < hi; ++c) {
                        for (const auto& tuple : chunks[c]) {
                            if (!block) {
                                block = std::make_shared<Block>();
                            }
                            const RamDomain* data = tupleData(tuple);
                            block->data.insert(block->data.end(), data, data + arity);
                            if (++block->rows == rowsPerBlock) {
                                out.push_back(std::move(block));
                                block.reset();
                            }
                        }
                    }
                    if (block) {
                        out.push_back(std::move(block));
                    }
                }
                // join small neighbouring blocks
                std::shared_ptr<Block> acc;
                for (auto& blocks : groupBlocks) {
                    for (auto& block : blocks) {
                        if (acc && acc->rows + block->rows <= rowsPerBlock) {
                            acc->data.insert(acc->data.end(), block->data.begin(), block->data.end());
                            acc->rows += block->rows;
                            continue;
                        }
                        if (acc) {
                            parts.push_back(std::move(acc));
                        }
                        acc = std::move(block);
                    }
                }
                if (acc) {
                    parts.push_back(std::move(acc));
                }
                done = true;
            }
#endif
        }
        if (!done) {
            copyRange(relation, parts);
        }
        std::size_t rows = 0;
        std::size_t rawBytes = 0;
        for (const auto& part : parts) {
            rows += part->rows;
            rawBytes += part->data.size() * sizeof(RamDomain);
        }
        {
            std::unique_lock<std::mutex> lock(st.mutex);
            // bound the copied tuples that wait to be written
            st.changed.wait(lock, [&] { return st.rawBytes < StreamState::RAW_LIMIT || st.failed; });
            for (auto& part : parts) {
                st.raw.push_back(std::move(part));
            }
            st.rawBytes += rawBytes;
            st.rows += rows;
            ++st.appends;
            st.copySeconds += since(t0);
        }
        st.changed.notify_all();
    }

    /**
     * Write everything queued, then finish() (close the file). Throws the first write error.
     * May run on an IO pool worker: it helps with formatting while it waits.
     */
    void streamClose() {
        StreamState& st = *stream;
        const auto t0 = StatsClock::now();
        {
            std::lock_guard<std::mutex> lock(st.mutex);
            st.closed = true;
            st.bytesAtClose = st.bytes;
            st.rawAtClose = st.rawBytes;
            st.writeAtClose = st.writeSeconds;
            st.waitFormatAtClose = st.waitFormatSeconds;
        }
        st.changed.notify_all();
        while (true) {
            std::vector<IOPool::TaskPtr> tasks;
            {
                std::unique_lock<std::mutex> lock(st.mutex);
                if (st.writerDone) {
                    break;
                }
                for (const auto& entry : st.formatting) {
                    tasks.push_back(entry.second);
                }
                if (tasks.empty()) {
                    st.changed.wait(lock, [&] { return st.writerDone || !st.formatting.empty(); });
                    continue;
                }
            }
            for (const auto& task : tasks) {
                st.pool->wait(task);
            }
            std::unique_lock<std::mutex> lock(st.mutex);
            st.changed.wait(lock, [&] {
                return st.writerDone || st.formatting.empty() || st.formatting.front().second != tasks.front();
            });
        }
        st.writer.join();
        if (st.error) {
            std::rethrow_exception(st.error);
        }
        finish();
        if (writeStatsEnabled()) {
            char buf[512];
            std::snprintf(buf, sizeof(buf),
                    "io-stats: stream %s rows=%zu bytes=%.3fG appends=%zu copy=%.3f write=%.3f "
                    "wait-format=%.3f format-cpu=%.3f close-wait=%.3f open=%.3f | after close: "
                    "bytes=%.3fG raw-in=%.3fG write=%.3f wait-format=%.3f\n",
                    statsName.c_str(), st.rows, st.bytes / 1e9, st.appends, st.copySeconds, st.writeSeconds,
                    st.waitFormatSeconds, st.formatNanos.load() / 1e9, since(t0), since(st.started),
                    (st.bytes - st.bytesAtClose) / 1e9, st.rawAtClose / 1e9, st.writeSeconds - st.writeAtClose,
                    st.waitFormatSeconds - st.waitFormatAtClose);
            std::cerr << buf;
        }
        stream.reset();
    }

    ~WriteStream() override {
        if (stream && stream->writer.joinable()) {
            // abandoned (the program stops on an error): stop writing, wait for queued work
            {
                std::lock_guard<std::mutex> lock(stream->mutex);
                stream->closed = true;
                stream->failed = true;
            }
            stream->changed.notify_all();
            stream->writer.join();
        }
    }

protected:
    const bool summary;
    /** Relation name, for SOUFFLE_IO_STATS=2 lines. */
    const std::string statsName;

    using StatsClock = std::chrono::steady_clock;
    static double since(StatsClock::time_point t0) {
        return std::chrono::duration<double>(StatsClock::now() - t0).count();
    }
    /** SOUFFLE_IO_STATS >= 2: print a timing breakdown of each big blocked write. */
    static bool writeStatsEnabled() {
        static const bool on = []() {
            const char* v = std::getenv("SOUFFLE_IO_STATS");
            return v != nullptr && std::atoi(v) >= 2;
        }();
        return on;
    }

    /** A block of consecutive tuples, formatted by formatBlock() and written by writeBlock(). */
    struct Block {
        std::vector<RamDomain> data;  // rows * arity values, row-major
        std::size_t rows = 0;
        std::string text;               // formatted output (text formats)
        std::shared_ptr<void> payload;  // formatted output (other formats)
        std::size_t budgetBytes = 0;    // bytes charged to IOBlockBudget (writeAllBlocks)
    };

    template <typename S, typename = void>
    struct HasPartition : std::false_type {};
    template <typename S>
    struct HasPartition<S, std::void_t<decltype(std::declval<const S&>().partition())>> : std::true_type {};
    template <typename S, typename = void>
    struct HasSize : std::false_type {};
    template <typename S>
    struct HasSize<S, std::void_t<decltype(std::declval<const S&>().size())>> : std::true_type {};

    /** State of a stream written in parts (streamStart()). */
    struct StreamState {
        /** Copied tuples waiting to be formatted, in bytes, above which streamRelation() waits. */
        static constexpr std::size_t RAW_LIMIT = std::size_t(4) << 30;
        IOPool* pool = nullptr;
        std::size_t window = 0;       // blocks being formatted at most while evaluation runs
        std::size_t closeWindow = 0;  // the same after streamClose()
        std::mutex mutex;
        std::condition_variable changed;
        std::deque<std::shared_ptr<Block>> raw;  // copied, not yet given to the pool
        std::deque<std::pair<std::shared_ptr<Block>, IOPool::TaskPtr>> formatting;  // in output order
        std::size_t rawBytes = 0;
        bool closed = false;
        bool failed = false;
        bool writerDone = false;
        std::exception_ptr error;
        std::thread writer;
        // statistics
        StatsClock::time_point started;
        std::size_t rows = 0, appends = 0, bytes = 0;
        double copySeconds = 0, writeSeconds = 0;
        double waitFormatSeconds = 0;              // writer waiting for the next block's format task
        std::atomic<std::uint64_t> formatNanos{0};  // CPU time of format tasks
        std::size_t bytesAtClose = 0, rawAtClose = 0;  // written / copied-not-formatted at streamClose()
        double writeAtClose = 0, waitFormatAtClose = 0;
    };
    std::unique_ptr<StreamState> stream;

    /**
     * Blocks of a stream formatted at once while evaluation runs (SOUFFLE_STREAM_WINDOW, default 4):
     * a stream only has to keep up with evaluation, and fewer IO threads at a time disturb
     * fewer evaluation threads. After streamClose() the whole IO pool formats.
     */
    static std::size_t streamWindow() {
        static const std::size_t window = []() -> std::size_t {
            if (const char* v = std::getenv("SOUFFLE_STREAM_WINDOW")) {
                const long n = std::atol(v);
                if (n > 0) {
                    return static_cast<std::size_t>(n);
                }
            }
            return 4;
        }();
        return window;
    }

    /** Writer thread of a stream: keeps up to `window` blocks formatting, writes them in order. */
    void streamWriterLoop() {
        StreamState& st = *stream;
        std::size_t written = 0;
        try {
            while (true) {
                std::pair<std::shared_ptr<Block>, IOPool::TaskPtr> entry;
                std::vector<std::shared_ptr<Block>> toFormat;
                {
                    std::unique_lock<std::mutex> lock(st.mutex);
                    st.changed.wait(lock, [&] { return !st.raw.empty() || !st.formatting.empty() || st.closed; });
                    if (st.failed) {
                        break;
                    }
                    const std::size_t window = st.closed ? st.closeWindow : st.window;
                    while (st.formatting.size() + toFormat.size() < window && !st.raw.empty()) {
                        st.rawBytes -= st.raw.front()->data.size() * sizeof(RamDomain);
                        toFormat.push_back(std::move(st.raw.front()));
                        st.raw.pop_front();
                    }
                }
                if (!toFormat.empty()) {
                    st.changed.notify_all();  // raw bytes went down
                    std::vector<std::pair<std::shared_ptr<Block>, IOPool::TaskPtr>> submitted;
                    for (auto& block : toFormat) {
                        auto task = st.pool->submit(
                                [this, block, &st]() {
                                    const auto f0 = StatsClock::now();
                                    formatBlock(*block);
                                    st.formatNanos += static_cast<std::uint64_t>(
                                            std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                    StatsClock::now() - f0)
                                                    .count());
                                },
                                true);
                        submitted.emplace_back(std::move(block), std::move(task));
                    }
                    std::lock_guard<std::mutex> lock(st.mutex);
                    for (auto& e : submitted) {
                        st.formatting.push_back(std::move(e));
                    }
                }
                {
                    std::lock_guard<std::mutex> lock(st.mutex);
                    if (st.formatting.empty()) {
                        if (st.closed && st.raw.empty()) {
                            break;
                        }
                        continue;
                    }
                    entry = st.formatting.front();
                }
                st.changed.notify_all();  // streamClose() may help with these
                const auto w0 = StatsClock::now();
                st.pool->wait(entry.second);
                const double waited = since(w0);
                if (entry.second->error()) {
                    std::rethrow_exception(entry.second->error());
                }
                const auto t0 = StatsClock::now();
                const std::size_t n = entry.first->text.size();
                writeBlock(*entry.first);
                written += n;
                bool closing;
                {
                    std::lock_guard<std::mutex> lock(st.mutex);
                    closing = st.closed;
                }
                if (!closing) {
                    streamWritten(written);
                }
                {
                    std::lock_guard<std::mutex> lock(st.mutex);
                    st.formatting.pop_front();
                    st.bytes = written;
                    st.writeSeconds += since(t0);
                    st.waitFormatSeconds += waited;
                }
                st.changed.notify_all();
            }
        } catch (...) {
            std::lock_guard<std::mutex> lock(st.mutex);
            st.error = std::current_exception();
            st.failed = true;
        }
        // format tasks refer to this stream: wait for those still queued
        std::vector<IOPool::TaskPtr> pending;
        {
            std::lock_guard<std::mutex> lock(st.mutex);
            for (const auto& e : st.formatting) {
                pending.push_back(e.second);
            }
        }
        for (const auto& task : pending) {
            st.pool->wait(task);
        }
        {
            std::lock_guard<std::mutex> lock(st.mutex);
            st.formatting.clear();
            st.raw.clear();
            st.rawBytes = 0;
            st.writerDone = true;
        }
        st.changed.notify_all();
    }

    /**
     * Streaming: `bytes` have been written so far and more will follow. A file format may
     * write older bytes to disk and drop them from the page cache here (see WriteFileCSV).
     */
    virtual void streamWritten(std::size_t /* bytes */) {}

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
     * True if blocks formatted and written on the calling thread are cheaper than writing tuple
     * by tuple (used without an IO pool, e.g. -j1 where --io-jobs resolves to 1).
     */
    virtual bool serialBlocks() const {
        return false;
    }

    /** writeAllBlocks() without a pool: copy, format and write one block at a time, in order. */
    template <typename T>
    void writeAllBlocksSerial(const T& relation) {
        const std::size_t rowsPerBlock = blockRows();
        Block block;
        for (const auto& tuple : relation) {
            if (block.rows == 0) {
                block.data.reserve(rowsPerBlock * arity);
            }
            const RamDomain* data = tupleData(tuple);
            block.data.insert(block.data.end(), data, data + arity);
            if (++block.rows == rowsPerBlock) {
                formatBlock(block);
                writeBlock(block);
                block = Block();
            }
        }
        if (block.rows > 0) {
            formatBlock(block);
            writeBlock(block);
        }
    }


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
        // timing breakdown (SOUFFLE_IO_STATS=2)
        const bool stats = writeStatsEnabled();
        const auto tStart = StatsClock::now();
        double wWrite = 0, wWaitFormat = 0, wWaitQueue = 0, pBlocked = 0;
        std::atomic<std::uint64_t> fmtNanos{0};
        std::uint64_t bytes = 0, rowsTotal = 0, blocks = 0;
        // shared limit of bytes in flight over all loads and stores (see IOBlockBudget)
        IOBlockBudget& budget = IOBlockBudget::instance();
        const std::size_t budgetLimit = IOBlockBudget::limit();
        std::atomic<std::size_t> ownCount{0};  // inFlight.size(), readable without `mutex`
        // estimated bytes of a block until formatted: copied values plus the formatted text
        // (largest formatted block of this store so far; before that 16 characters per value)
        std::atomic<std::size_t> blockBytes{rowsPerBlock * arity * (sizeof(RamDomain) + 16)};
        std::atomic<bool> failedFlag{false};   // writerFailed, readable without `mutex`

        std::thread writer([&]() {
            try {
                while (true) {
                    Entry entry;
                    auto t0 = StatsClock::now();
                    {
                        std::unique_lock<std::mutex> lock(mutex);
                        changed.wait(lock, [&] { return !inFlight.empty() || producerDone; });
                        if (inFlight.empty()) {
                            break;
                        }
                        entry = inFlight.front();
                    }
                    if (stats) {
                        wWaitQueue += since(t0);
                        t0 = StatsClock::now();
                    }
                    pool.wait(entry.second);
                    if (entry.second->error()) {
                        std::rethrow_exception(entry.second->error());
                    }
                    if (stats) {
                        wWaitFormat += since(t0);
                        t0 = StatsClock::now();
                        bytes += entry.first->text.size();
                    }
                    writeBlock(*entry.first);
                    if (stats) {
                        wWrite += since(t0);
                    }
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        inFlight.pop_front();
                        ownCount.store(inFlight.size());
                    }
                    changed.notify_all();
                    if (entry.first->budgetBytes > 0) {
                        budget.release(entry.first->budgetBytes);
                        entry.first->budgetBytes = 0;
                    } else if (budgetLimit > 0) {
                        budget.poke();
                    }
                }
            } catch (...) {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    writerError = std::current_exception();
                    writerFailed = true;
                    failedFlag.store(true);
                    changed.notify_all();
                }
                if (budgetLimit > 0) {
                    budget.poke();
                }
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
            if (budgetLimit > 0 && ownCount.load() >= IOBlockBudget::OWN) {
                const std::size_t n = std::max<std::size_t>(blockBytes.load(), 1);
                if (budget.tryAcquire(budgetLimit, n)) {
                    block->budgetBytes = n;
                } else {
                    // all queued blocks formatted first: the writer can always make progress
                    const auto t0 = StatsClock::now();
                    helpFormat();
                    if (budget.acquireOr(budgetLimit, n, [&] {
                            return ownCount.load() < IOBlockBudget::OWN || failedFlag.load();
                        })) {
                        block->budgetBytes = n;
                    }
                    if (stats) {
                        pBlocked += since(t0);
                    }
                }
            }
            auto task = pool.submit(
                    [this, block, stats, &fmtNanos, &blockBytes]() {
                        const auto t0 = StatsClock::now();
                        const std::size_t copied = block->data.capacity() * sizeof(RamDomain);
                        formatBlock(*block);
                        const std::size_t formatted = copied + block->text.capacity();
                        std::size_t seen = blockBytes.load(std::memory_order_relaxed);
                        while (formatted > seen &&
                                !blockBytes.compare_exchange_weak(seen, formatted, std::memory_order_relaxed)) {
                        }
                        if (stats) {
                            fmtNanos += static_cast<std::uint64_t>(
                                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                                            StatsClock::now() - t0)
                                            .count());
                        }
                    },
                    true);
            if (stats) {
                rowsTotal += block->rows;
                ++blocks;
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                inFlight.emplace_back(std::move(block), std::move(task));
                ownCount.store(inFlight.size());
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
                const auto t0 = StatsClock::now();
                helpFormat();
                std::unique_lock<std::mutex> lock(mutex);
                changed.wait(lock, [&] { return inFlight.size() <= maxInFlight || writerFailed; });
                if (stats) {
                    pBlocked += since(t0);
                }
                return !writerFailed;
            }
        };
        std::exception_ptr producerError;
        double pDone = 0;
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
            pDone = since(tStart);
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
            if (entry.first->budgetBytes > 0) {
                // not written (the writer failed)
                budget.release(entry.first->budgetBytes);
                entry.first->budgetBytes = 0;
            }
        }
        if (stats && rowsTotal >= 1000000) {
            const double total = since(tStart);
            char buf[512];
            std::snprintf(buf, sizeof(buf),
                    "io-stats: write %s rows=%llu blocks=%llu bytes=%.3fG total=%.3f produce=%.3f "
                    "(blocked %.3f) format-cpu=%.3f writer: write=%.3f (%.2f GB/s) wait-format=%.3f "
                    "wait-queue=%.3f\n",
                    statsName.c_str(), static_cast<unsigned long long>(rowsTotal),
                    static_cast<unsigned long long>(blocks), bytes / 1e9, total, pDone, pBlocked,
                    fmtNanos.load() / 1e9, wWrite, wWrite > 0 ? bytes / 1e9 / wWrite : 0.0, wWaitFormat,
                    wWaitQueue);
            std::cerr << buf;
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
