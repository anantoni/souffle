/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file AsyncIO.h
 *
 * Parallel loading and writing of relations (--io-jobs=N), shared by the
 * interpreter and by compiled programs. See docs/parallel-io.md.
 *
 * - Loads: at program start every eligible .input is queued on the IO pool
 *   (biggest input files first). The original load statement then only waits for
 *   its load and reports its error exactly as before.
 * - Stores: an eligible .output is queued on the IO pool and evaluation goes
 *   on. Anything that changes the relation afterwards (clear, swap, another
 *   load) first waits for the store; all stores are joined before the
 *   program ends. A store error is reported at the next IO statement, wait
 *   or the end of the program, with the same message as before.
 *
 * Eligible = IO type `file` or `parquet` (other types run synchronously as
 * before). A load is not prefetched if its file is also written by a store
 * of the same program, or if an earlier load of the same relation is prefetched
 * (it then runs at its statement, after that load). Stores to the same file
 * are kept in program order.
 *
 * With io-jobs <= 1 nothing here is used and IO runs as before.
 * SOUFFLE_IO_STATS=1 prints timing totals to stderr at the end of the run.
 *
 ***********************************************************************/

#pragma once

#include "souffle/RecordTable.h"
#include "souffle/SymbolTable.h"
#include "souffle/datastructure/SymbolTableImpl.h"
#include "souffle/io/IOPool.h"
#include "souffle/io/IOSystem.h"
#include "souffle/utility/json11.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <iterator>
#include <limits>
#include <unordered_set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <sys/stat.h>
#ifndef _WIN32
#include <sys/resource.h>
#endif
#ifdef __linux__
#include <sched.h>
#endif

namespace souffle {

/**
 * A SymbolTable that only collects the symbols it is asked to encode (encode returns 0).
 * Thread-safe (sharded). Used to find all input symbols before interning them in order.
 */
class SymbolCollector : public SymbolTable {
public:
    // many shards: fewer threads wait on one shard mutex (256: 0.57 s, 4096: 0.37 s to collect
    // the 2.75 M symbols of a 1.7 GB input on 16 threads)
    static constexpr std::size_t SHARDS = 4096;

    RamDomain encode(const std::string& symbol) override {
        const std::size_t h = std::hash<std::string>()(symbol);
        // per-thread cache of symbols this thread already put into this collector: repeated
        // symbols (the same few names on many lines) skip the shard mutex. Faster parsing made
        // the threads queue on the mutexes of hot shards (futex time).
        Recent& recent = recentOfThread();
        if (recent.owner != id) {
            recent.owner = id;
            for (auto& s : recent.slots) {
                s.clear();
                s.shrink_to_fit();
            }
            recent.used.assign(Recent::SLOTS, 0);
        }
        const std::size_t slot = (h / SHARDS) % Recent::SLOTS;
        if (recent.used[slot] != 0 && recent.slots[slot] == symbol) {
            return 0;
        }
        {
            auto& shard = shards[h % SHARDS];
            std::lock_guard<std::mutex> lock(shard.mutex);
            shard.symbols.insert(symbol);
        }
        recent.slots[slot] = symbol;
        recent.used[slot] = 1;
        return 0;
    }
    RamDomain unsafeEncode(const std::string& symbol) override {
        return encode(symbol);
    }
    std::pair<RamDomain, bool> findOrInsert(const std::string& symbol) override {
        return std::make_pair(encode(symbol), false);
    }
    bool weakContains(const std::string&) const override {
        return false;
    }
    const std::string& decode(const RamDomain) const override {
        throw std::logic_error("SymbolCollector::decode");
    }
    const std::string& unsafeDecode(const RamDomain) const override {
        throw std::logic_error("SymbolCollector::decode");
    }
    iterator begin() const override {
        throw std::logic_error("SymbolCollector::begin");
    }
    iterator end() const override {
        throw std::logic_error("SymbolCollector::end");
    }

    /** Move the symbols of one shard out (unordered). */
    std::vector<std::string> take(std::size_t shard) {
        auto& set = shards[shard].symbols;
        std::vector<std::string> out;
        out.reserve(set.size());
        while (!set.empty()) {
            out.push_back(std::move(set.extract(set.begin()).value()));
        }
        return out;
    }

private:
    struct Shard {
        std::mutex mutex;
        std::unordered_set<std::string> symbols;
    };
    struct Recent {
        static constexpr std::size_t SLOTS = 4096;
        std::uint64_t owner = 0;  // id of the collector the slots belong to (0: none)
        std::vector<std::string> slots = std::vector<std::string>(SLOTS);
        std::vector<char> used = std::vector<char>(SLOTS, 0);
    };
    static Recent& recentOfThread() {
        static thread_local Recent recent;
        return recent;
    }
    static std::uint64_t nextId() {
        static std::atomic<std::uint64_t> next{1};
        return next++;
    }
    const std::uint64_t id = nextId();
    Shard shards[SHARDS];
};

/**
 * Symbol collector of the sharded pre-interning (default, see AsyncIO::preinternSorted()).
 * Lock-free: one table of chained buckets shared by the reading threads, sized from the
 * input bytes; a new symbol is pushed onto its bucket with one compare-and-swap. A node
 * holds the symbol's bytes and its hash and lives in an arena of the thread that found the
 * symbol first (bump allocation, freed with the collector), so no lock, no allocation and
 * no shared counter per symbol. A small per-thread cache of recently seen symbols skips the
 * shared table for repeats. The hash is computed once here and carried to the symbol table
 * insert (SymbolTableImpl::hashOf()).
 */
class ShardedSymbolCollector : public SymbolTable {
public:
    struct Node {
        Node* next;
        std::size_t hash;
        std::size_t size;
        std::string_view view() const {
            return std::string_view(reinterpret_cast<const char*>(this + 1), size);
        }
    };

    explicit ShardedSymbolCollector(std::size_t inputBytes) {
        // Doop: one new symbol per ~500 input bytes; 1 bucket per 256 bytes keeps chains short
        std::size_t n = std::size_t(1) << 12;
        while (n < inputBytes / 256 && n < (std::size_t(1) << 27)) {
            n <<= 1;
        }
        bucketCount = n;
        // calloc: large blocks come zeroed from the OS (no memset); all-zero is a null pointer
        buckets = static_cast<std::atomic<Node*>*>(std::calloc(n, sizeof(std::atomic<Node*>)));
        if (buckets == nullptr) {
            throw std::bad_alloc();
        }
    }
    ~ShardedSymbolCollector() override {
        std::free(buckets);
    }
    ShardedSymbolCollector(const ShardedSymbolCollector&) = delete;
    ShardedSymbolCollector& operator=(const ShardedSymbolCollector&) = delete;

    RamDomain encode(const std::string& symbol) override {
        add(symbol);
        return 0;
    }
    RamDomain unsafeEncode(const std::string& symbol) override {
        return encode(symbol);
    }
    std::pair<RamDomain, bool> findOrInsert(const std::string& symbol) override {
        return std::make_pair(encode(symbol), false);
    }
    bool weakContains(const std::string&) const override {
        return false;
    }
    const std::string& decode(const RamDomain) const override {
        throw std::logic_error("ShardedSymbolCollector::decode");
    }
    const std::string& unsafeDecode(const RamDomain) const override {
        throw std::logic_error("ShardedSymbolCollector::decode");
    }
    iterator begin() const override {
        throw std::logic_error("ShardedSymbolCollector::begin");
    }
    iterator end() const override {
        throw std::logic_error("ShardedSymbolCollector::end");
    }

    std::size_t bucketsCount() const {
        return bucketCount;
    }

    /** Head of bucket b (after collection: no concurrent adds). */
    const Node* head(std::size_t b) const {
        return buckets[b].load(std::memory_order_acquire);
    }

    /** Number of distinct symbols collected (after collection). */
    std::size_t size() const {
        std::lock_guard<std::mutex> lock(arenasMutex);
        std::size_t n = 0;
        for (const auto& a : arenas) {
            n += a->count;
        }
        return n;
    }

private:
    struct Arena {
        static constexpr std::size_t CHUNK = std::size_t(1) << 20;
        std::vector<std::unique_ptr<char[]>> chunks;
        char* cur = nullptr;
        char* end = nullptr;
        std::size_t count = 0;  // nodes published

        Node* allocate(std::size_t size) {
            const std::size_t bytes = (sizeof(Node) + size + 7) & ~std::size_t(7);
            if (static_cast<std::size_t>(end - cur) < bytes) {
                const std::size_t chunk = std::max(CHUNK, bytes);
                chunks.emplace_back(new char[chunk]);
                cur = chunks.back().get();
                end = cur + chunk;
            }
            Node* node = reinterpret_cast<Node*>(cur);
            cur += bytes;
            return node;
        }
        /** Give back the last allocation (a node that lost the race for its symbol). */
        void undo(Node* node) {
            cur = reinterpret_cast<char*>(node);
        }
    };

    struct Local {
        static constexpr std::size_t SLOTS = 4096;
        std::uint64_t owner = 0;
        Arena* arena = nullptr;
        std::vector<const Node*> recent = std::vector<const Node*>(SLOTS, nullptr);
    };

    static Local& localOfThread() {
        static thread_local Local local;
        return local;
    }

    static std::uint64_t nextId() {
        static std::atomic<std::uint64_t> next{1};
        return next++;
    }

    static bool equal(const Node* n, std::size_t h, std::string_view s) {
        return n->hash == h && n->size == s.size() && std::memcmp(n + 1, s.data(), s.size()) == 0;
    }

    void add(std::string_view symbol) {
        const std::size_t h = std::hash<std::string_view>()(symbol);
        Local& local = localOfThread();
        if (local.owner != id) {
            local.owner = id;
            std::fill(local.recent.begin(), local.recent.end(), nullptr);
            std::lock_guard<std::mutex> lock(arenasMutex);
            arenas.push_back(std::make_unique<Arena>());
            local.arena = arenas.back().get();
        }
        const Node*& slot = local.recent[(h >> 40) & (Local::SLOTS - 1)];
        if (slot != nullptr && equal(slot, h, symbol)) {
            return;
        }
        std::atomic<Node*>& bucket = buckets[h & (bucketCount - 1)];
        Node* head = bucket.load(std::memory_order_acquire);
        for (const Node* n = head; n != nullptr; n = n->next) {
            if (equal(n, h, symbol)) {
                slot = n;
                return;
            }
        }
        Node* node = local.arena->allocate(symbol.size());
        node->hash = h;
        node->size = symbol.size();
        std::memcpy(node + 1, symbol.data(), symbol.size());
        Node* searchedTo = head;
        while (true) {
            node->next = head;
            if (bucket.compare_exchange_weak(head, node, std::memory_order_release, std::memory_order_acquire)) {
                ++local.arena->count;
                slot = node;
                return;
            }
            // another thread pushed: look at the new nodes only
            for (const Node* n = head; n != searchedTo; n = n->next) {
                if (equal(n, h, symbol)) {
                    local.arena->undo(node);
                    slot = n;
                    return;
                }
            }
            searchedTo = head;
        }
    }

    const std::uint64_t id = nextId();
    std::size_t bucketCount;
    std::atomic<Node*>* buckets;
    mutable std::mutex arenasMutex;
    std::vector<std::unique_ptr<Arena>> arenas;
};

class AsyncIO {
public:
    using Directives = std::map<std::string, std::string>;

    AsyncIO()
            : startTime(Clock::now()), statsEnabled(envFlag("SOUFFLE_IO_STATS")),
              statsLevel(statsEnabled ? std::atoi(std::getenv("SOUFFLE_IO_STATS")) : 0) {}

    AsyncIO(const AsyncIO&) = delete;
    AsyncIO& operator=(const AsyncIO&) = delete;

    ~AsyncIO() {
        streams.clear();  // abandoned streams stop their writer threads while the pool still runs
        pool.reset();
    }

    /**
     * Number of IO threads: `requested` if positive, otherwise the SOUFFLE_IO_JOBS
     * environment variable, otherwise `evalThreads` (the -j value; 0 = OpenMP's default, so
     * IO gets as many threads as evaluation, docs/defaults.md); but not more than the number of CPUs the process
     * may run on (its affinity mask), or 2 if that is less. Always 1 without OpenMP, because
     * the symbol table is then not thread-safe.
     *
     * More IO threads than CPUs only take turns on the same CPUs and keep their blocks and
     * allocator caches resident. Two threads, not one, keep the sorted symbol ids of
     * parallel loading (see docs/parallel-io.md), which made evaluation faster. Doop on one
     * core, io-jobs 16 / 2 / 1: avrora 89.9 s 3.7 GB / 88.9 s 3.0 GB / 81.7 s 2.9 GB,
     * h2 1cs 945 s 46.1 GB / 940 s 45.2 GB / 1042 s 44.6 GB.
     * SOUFFLE_IO_JOBS_CAP=0 turns the cap off (old behaviour). With SOUFFLE_IO_CPUS the cap is
     * the number of CPUs in that list (IO threads run there, see IOPool::ioCpus()), so IO
     * may use more threads than evaluation (-j).
     */
    static std::size_t resolveJobs(std::size_t requested, std::size_t evalThreads = 1) {
#ifdef IS_PARALLEL
        std::size_t jobs = evaluationLanes(evalThreads);
        if (requested > 0) {
            jobs = requested;
        } else if (const char* env = std::getenv("SOUFFLE_IO_JOBS")) {
            char* end = nullptr;
            const long n = std::strtol(env, &end, 10);
            if (end != env && *end == '\0' && n > 0) {
                jobs = static_cast<std::size_t>(n);
            }
        }
        return std::min(jobs, std::max<std::size_t>(2, cpusAvailable()));
#else
        (void)requested;
        (void)evalThreads;
        return 1;
#endif
    }

    /** CPUs in the process's affinity mask (no limit if unknown or SOUFFLE_IO_JOBS_CAP=0). */
    static std::size_t cpusAvailable() {
        const char* cap = std::getenv("SOUFFLE_IO_JOBS_CAP");
        if (cap != nullptr && std::string(cap) == "0") {
            return std::numeric_limits<std::size_t>::max();
        }
#ifdef __linux__
        std::size_t ioCount = 0;
        if (IOPool::ioCpus(&ioCount) != nullptr) {
            return ioCount;  // SOUFFLE_IO_CPUS: the IO threads' own CPUs
        }
        cpu_set_t mask;
        CPU_ZERO(&mask);
        if (sched_getaffinity(0, sizeof(mask), &mask) == 0) {
            const int n = CPU_COUNT(&mask);
            if (n > 0) {
                return static_cast<std::size_t>(n);
            }
        }
#endif
        return std::numeric_limits<std::size_t>::max();
    }

    /** Symbols to reserve in the symbol table before parallel loading (SOUFFLE_SYMBOL_RESERVE). */
    static std::size_t symbolReserveHint() {
        if (const char* env = std::getenv("SOUFFLE_SYMBOL_RESERVE")) {
            char* end = nullptr;
            const long long n = std::strtoll(env, &end, 10);
            if (end != env && *end == '\0' && n > 0) {
                return static_cast<std::size_t>(n);
            }
        }
        return 0;
    }

    /** Number of symbol/record table lanes used by evaluation threads (numThreads 0 = OpenMP default). */
    static std::size_t evaluationLanes(std::size_t numThreads) {
#ifdef _OPENMP
        if (numThreads == 0) {
            return static_cast<std::size_t>(omp_get_max_threads());
        }
#endif
        return numThreads == 0 ? 1 : numThreads;
    }

    /**
     * Start the IO pool with `jobs` threads (no-op if jobs <= 1). IO threads use the
     * symbol/record table lanes firstLane .. firstLane+jobs-1; the tables must have
     * at least firstLane+jobs lanes.
     */
    void start(std::size_t jobs, std::size_t firstLane) {
        startTime = Clock::now();
        ioJobs = jobs;
        prefetchedIds.clear();
        prefetchedRels.clear();
        storeTargets.clear();
        if (jobs > 1 && !pool) {
            pool = std::make_unique<IOPool>(jobs, firstLane);
        }
    }

    bool enabled() const {
        return pool != nullptr;
    }

    /** Stop the IO threads (after waitAll()). */
    void stop() {
        pool.reset();
    }

    /**
     * End of the run (after waitAll()). If the process exits right after it (`exiting`, the
     * standalone program), the IO threads are not joined: they stay parked and end with the
     * process. A joined thread first hands its allocator heap back (mimalloc collects and
     * purges the pages of the heap at thread exit), which took seconds after large runs with
     * many IO threads. SOUFFLE_IO_JOIN_AT_EXIT=1: join them anyway.
     */
    void stopAtEnd(bool exiting) {
        if (exiting && !envFlag("SOUFFLE_IO_JOIN_AT_EXIT")) {
            return;
        }
        stop();
    }

    /** True if a load/store with these directives may run on the IO pool. */
    static bool deferrable(const Directives& d) {
        auto it = d.find("IO");
        return it != d.end() && (it->second == "file" || it->second == "parquet");
    }

    /** Record the file written by a store, so that loads of the same file are not prefetched. */
    void addStoreTarget(const Directives& d) {
        if (deferrable(d)) {
            storeTargets.insert(targetPath(d, false));
        }
    }

    /**
     * Queue the load with id `id` if it is eligible. `fn` performs the load and may throw.
     * Only the first load of a relation is queued: two loads into one relation must not run
     * at the same time (a load checks that the relation is empty and then bulk loads it,
     * BulkInsert.h; two concurrent loads both see it empty, and the second one aborts on
     * btree::bulkLoad's assert(empty()) or, if they overlap, both build the tree). A later load
     * of the same relation runs at its own statement, after waitRelation() has waited for the
     * first one, in program order as with --io-jobs=1.
     * @return true if queued; then the load statement must call finishLoad(id).
     */
    bool prefetch(std::size_t id, const void* rel, const Directives& d, std::function<void()> fn,
            const std::string& relName) {
        if (!enabled() || !deferrable(d) || storeTargets.count(targetPath(d, true)) > 0 ||
                prefetchedRels.count(rel) > 0 || !prefetchedIds.insert(id).second) {
            return false;
        }
        prefetchedRels.insert(rel);
        auto task = IOPool::makeTask([this, fn = std::move(fn), relName]() {
            const auto t0 = Clock::now();
            try {
                fn();
            } catch (...) {
                noteLoad(t0, relName);
                throw;
            }
            noteLoad(t0, relName);
        });
        // queued by startPrefetched(), biggest files first
        pendingLoads.push_back({fileSize(targetPath(d, true)), pendingLoads.size(), task, d});
        loads[id] = std::make_pair(task, relName);
        relTasks[rel].push_back(task);
        return true;
    }

    /**
     * Queue the loads registered by prefetch(): biggest input files first, so that the
     * longest loads do not start last (SOUFFLE_IO_ORDER=program keeps program order).
     */
    void startPrefetched(SymbolTableImpl* symbols = nullptr, RecordTable* records = nullptr) {
        if (pendingLoads.empty()) {
            return;
        }
        if (symbols != nullptr && records != nullptr && sortedInterning()) {
            preinternSorted(*symbols, *records);
        }
        const char* order = std::getenv("SOUFFLE_IO_ORDER");
        if (order == nullptr || std::string(order) != "program") {
            std::stable_sort(pendingLoads.begin(), pendingLoads.end(),
                    [](const PendingLoad& a, const PendingLoad& b) { return a.size > b.size; });
        }
        for (auto& load : pendingLoads) {
            pool->enqueue(load.task);
        }
        pendingLoads.clear();
    }

    bool isPrefetched(std::size_t id) const {
        return loads.count(id) > 0;
    }

    /** Wait for a prefetched load; on error print the usual message and exit. */
    void finishLoad(std::size_t id) {
        startPrefetched();
        checkErrors();
        auto it = loads.find(id);
        if (it == loads.end()) {
            return;
        }
        auto task = it->second.first;
        const std::string relName = it->second.second;
        loads.erase(it);
        const auto t0 = Clock::now();
        pool->wait(task);
        addTime(loadWait, t0);
        if (statsLevel >= 3) {
            // each wait of the evaluation for a load (SOUFFLE_IO_STATS=3)
            std::fprintf(stderr, "io-wait: %s at=%.3f waited=%.3f\n", relName.c_str(), seconds(startTime) - seconds(t0),
                    seconds(t0));
        }
        if (auto err = task->error()) {
            try {
                std::rethrow_exception(err);
            } catch (std::exception& e) {
                fail("Error loading " + relName + " data: " + e.what() + "\n");
            } catch (...) {
                fail("Error loading " + relName + " data: unknown error\n");
            }
        }
    }

    /** Queue a store of relation `rel`. `fn` performs the store and may throw. */
    void submitStore(const void* rel, const Directives& d, std::function<void()> fn) {
        startPrefetched();
        checkErrors();
        const std::string path = targetPath(d, false);
        auto prev = pathTasks.find(path);
        if (prev != pathTasks.end()) {
            // keep stores to the same file in program order
            const auto t0 = Clock::now();
            pool->wait(prev->second);
            addTime(storeWait, t0);
            checkErrors();
        }
        const double submittedAt = seconds(startTime);
        std::string storeName = d.count("name") > 0 ? d.at("name") : path;
        auto task = pool->submit([this, fn = std::move(fn), submittedAt, storeName]() {
            const auto t0 = Clock::now();
            try {
                fn();
            } catch (std::exception& e) {
                noteStoreError(e.what());
            } catch (...) {
                noteStoreError("Error: unknown error while writing a relation\n");
            }
            std::lock_guard<std::mutex> lock(statsMutex);
            ++storeCount;
            storeBusy += seconds(t0);
            if (statsLevel >= 2) {
                const double end = seconds(startTime);
                storeTimes.push_back({submittedAt, end - seconds(t0), end, storeName});
            }
        });
        relTasks[rel].push_back(task);
        pathTasks[path] = task;
        stores.push_back(task);
    }

    /**
     * Streamed output (default; SOUFFLE_STREAM_OUTPUT=0 turns it off): an output relation computed in a fixpoint
     * loop is written while the loop runs. The program calls streamBegin() before the loop and
     * streamAppend() with the relation's tuples so far and then with each round's new tuples;
     * its store statement then calls streamFinish() instead of writing the relation.
     * The rows are the same; their order is the order in which they were found. Only used
     * for relations with a record or ADT column and more than one evaluation thread, where
     * the order of the rows already depends on thread timing.
     */
    static bool streamingEnabled() {
        static const bool enabled = []() {
            const char* v = std::getenv("SOUFFLE_STREAM_OUTPUT");
            return v == nullptr || std::string(v) != "0";
        }();
        return enabled;
    }

    /** Start streaming output `id` to the store with directives `d`. False if it is not streamed. */
    bool streamBegin(std::size_t id, const Directives& directives, const SymbolTable& symbols,
            const RecordTable& records) {
        const Directives d = IODefault::resolve(directives);
        // CSV files (not compressed) and Parquet files
        if (!enabled() || !streamingEnabled() || !deferrable(d) ||
                (d.at("IO") == "file" && d.count("compress") > 0)) {
            return false;
        }
#ifdef _OPENMP
        // with one evaluation thread record ids, and so the row order, do not depend on timing
        if (omp_get_max_threads() <= 1) {
            return false;
        }
#else
        return false;
#endif
        startPrefetched();
        checkErrors();
        const std::string path = targetPath(d, false);
        auto prev = pathTasks.find(path);
        if (prev != pathTasks.end()) {
            pool->wait(prev->second);
            checkErrors();
        }
        streams.erase(id);
        // created on an IO thread, as for a store (a Parquet writer then encodes on the IO pool's threads)
        std::shared_ptr<WriteStream> writer;
        auto create = pool->submit(
                [&]() { writer = IOSystem::getInstance().getWriter(d, symbols, records); }, true);
        pool->wait(create);
        if (create->error()) {
            std::rethrow_exception(create->error());
        }
        if (!writer->streamable()) {
            return false;  // the store writes the file as usual
        }
        writer->streamStart(*pool);
        streams[id] = {std::move(writer), d};
        return true;
    }

    /** Queue a copy of the tuples of `rel` for output `id` (no-op if it is not streamed). */
    template <typename Rel>
    void streamAppend(std::size_t id, const Rel& rel) {
        auto it = streams.find(id);
        if (it != streams.end()) {
            it->second.first->streamRelation(rel);
        }
    }

    /** At the store of output `id`: finish its stream in the background. False if it was not streamed. */
    bool streamFinish(std::size_t id, const void* rel) {
        auto it = streams.find(id);
        if (it == streams.end()) {
            return false;
        }
        auto writer = std::move(it->second.first);
        const Directives d = std::move(it->second.second);
        streams.erase(it);
        submitStore(rel, d, [writer]() { writer->streamClose(); });
        return true;
    }

    /** Wait for all queued loads/stores of a relation (before it is changed). */
    void waitRelation(const void* rel) {
        if (!enabled()) {
            return;
        }
        startPrefetched();
        auto it = relTasks.find(rel);
        if (it != relTasks.end()) {
            const auto t0 = Clock::now();
            for (auto& task : it->second) {
                pool->wait(task);
            }
            relTasks.erase(it);
            addTime(storeWait, t0);
        }
        checkErrors();
    }

    /** Report a store error noticed so far: print its message and exit. */
    void checkErrors() {
        std::string msg;
        {
            std::lock_guard<std::mutex> lock(errorMutex);
            if (!hasStoreError) {
                return;
            }
            msg = storeError;
        }
        fail(msg);
    }

    /** Wait for all IO tasks, report errors, print statistics if asked. */
    void waitAll() {
        const auto t0 = Clock::now();
        if (enabled()) {
            startPrefetched();
            for (auto& task : stores) {
                pool->wait(task);
            }
            for (auto& entry : loads) {
                pool->wait(entry.second.first);
            }
            stores.clear();
            relTasks.clear();
            pathTasks.clear();
        }
        addTime(finalWait, t0);
        checkErrors();
        printStats();
    }

    /** Time a load or store that runs synchronously on the calling thread (for SOUFFLE_IO_STATS). */
    template <typename F>
    void runSync(bool isLoad, F&& f) {
        if (!statsEnabled) {
            f();
            return;
        }
        const auto t0 = Clock::now();
        struct Note {
            AsyncIO& self;
            bool isLoad;
            Clock::time_point t0;
            ~Note() {
                if (isLoad) {
                    self.noteLoad(t0);
                    self.addTime(self.loadWait, t0);
                } else {
                    std::lock_guard<std::mutex> lock(self.statsMutex);
                    ++self.storeCount;
                    self.storeBusy += seconds(t0);
                    self.storeWait += seconds(t0);
                }
            }
        } note{*this, isLoad, t0};
        f();
    }

    /** Path of the file a load/store reads or writes (best effort; used to detect conflicts). */
    static std::string targetPath(const Directives& directives, bool input) {
        const Directives d = IODefault::resolve(directives);
        auto get = [&](const std::string& key, const std::string& def) {
            auto it = d.find(key);
            return it == d.end() ? def : it->second;
        };
        const std::string io = get("IO", "");
        std::string ext;
        if (io == "parquet") {
            ext = ".parquet";
        } else if (input) {
            ext = ".facts";
        } else {
            ext = d.count("compress") > 0 ? ".csv.gz" : ".csv";
        }
        std::string name = get("filename", get("name", "") + ext);
        if (!name.empty() && name.front() == '/') {
            return name;
        }
        return get(input ? "fact-dir" : "output-dir", ".") + "/" + name;
    }

private:
    using Clock = std::chrono::steady_clock;

    static std::size_t fileSize(const std::string& path) {
        struct stat st;
        if (::stat(path.c_str(), &st) != 0) {
            return 0;
        }
        return static_cast<std::size_t>(st.st_size);
    }

    struct PendingLoad {
        std::size_t size;
        std::size_t order;
        IOPool::TaskPtr task;
        Directives directives;
    };

    /** Relation that drops its tuples (input of the symbol-collecting pass). */
    struct DiscardRelation {
        void insert(const RamDomain*) {}
    };

    /** Run f(0..n-1) as pool tasks and wait for them. */
    template <typename F>
    void runTasks(std::size_t n, F&& f) {
        std::vector<IOPool::TaskPtr> tasks;
        for (std::size_t i = 0; i < n; ++i) {
            tasks.push_back(pool->submit([&f, i]() { f(i); }));
        }
        for (auto& task : tasks) {
            pool->wait(task);
            if (task->error()) {
                std::rethrow_exception(task->error());
            }
        }
    }

    /**
     * Sorted interning is the default with io-jobs > 1: interning from several threads makes
     * ids follow thread timing, which slowed evaluation by 4-10% (measured on Doop);
     * sorted ids made it faster than with one IO thread. SOUFFLE_IO_INTERN=arrival keeps
     * ids in arrival order.
     */
    static bool sortedInterning() {
        const char* v = std::getenv("SOUFFLE_IO_INTERN");
        return v == nullptr || std::string(v) != "arrival";
    }

    /**
     * Sorted interning (default; SOUFFLE_IO_INTERN=arrival turns it off): read all queued
     * inputs once, only collecting their symbols;
     * sort the symbols (byte order, parallel sample sort) and intern them with consecutive
     * ids in that order (in parallel, each at its sorted position). The loads that follow then only look
     * symbols up, so ids do not depend on thread timing and follow sorted order.
     * Skipped if an input has record or ADT columns.
     */
    void preinternSorted(SymbolTableImpl& symbols, RecordTable& records) {
        for (auto& load : pendingLoads) {
            // only the attributes of the loaded relation matter (the type info lists all records)
            auto it = load.directives.find("types");
            if (it == load.directives.end()) {
                continue;
            }
            std::string error;
            const auto types = json11::Json::parse(it->second, error);
            for (const auto& type : types["relation"]["types"].array_items()) {
                const std::string& t = type.string_value();
                if (!t.empty() && (t[0] == 'r' || t[0] == '+')) {
                    return;
                }
            }
        }
        if (shardedPreintern()) {
            preinternSharded(symbols, records);
            return;
        }
        const auto t0 = Clock::now();
        const double cpu0 = processCpu();
        auto collector = std::make_unique<SymbolCollector>();
        std::vector<IOPool::TaskPtr> tasks;
        for (auto& load : pendingLoads) {
            tasks.push_back(pool->submit([&collector, &records, d = load.directives]() {
                DiscardRelation discard;
                IOSystem::getInstance().getReader(d, *collector, records)->readAll(discard);
            }));
        }
        for (auto& task : tasks) {
            pool->wait(task);  // errors are reported by the real load
        }
        const auto tCollected = Clock::now();
        // sample sort: split the symbols into buckets by splitters, sort the buckets in parallel
        // the collector has many small shards (less lock contention); sort in 256 groups of them
        const std::size_t shardCount = std::min<std::size_t>(256, SymbolCollector::SHARDS);
        std::vector<std::vector<std::string>> source(shardCount);
        runTasks(shardCount, [&](std::size_t s) {
            for (std::size_t j = s; j < SymbolCollector::SHARDS; j += shardCount) {
                auto part = collector->take(j);
                if (source[s].empty()) {
                    source[s] = std::move(part);
                } else {
                    source[s].insert(source[s].end(), std::make_move_iterator(part.begin()),
                            std::make_move_iterator(part.end()));
                }
            }
        });
        collector.reset();
        const std::size_t bucketCount = 8 * pool->size();
        std::vector<std::string> splitters;
        {
            std::vector<std::string> sample;
            for (auto& shard : source) {
                for (std::size_t k = 0; k < shard.size(); k += 997) {
                    sample.push_back(shard[k]);
                }
            }
            std::sort(sample.begin(), sample.end());
            for (std::size_t i = 1; i < bucketCount && !sample.empty(); ++i) {
                splitters.push_back(sample[i * sample.size() / bucketCount]);
            }
        }
        const std::size_t buckets = splitters.size() + 1;
        std::vector<std::vector<std::vector<std::string>>> parts(
                shardCount, std::vector<std::vector<std::string>>(buckets));
        runTasks(shardCount, [&](std::size_t s) {
            for (auto& symbol : source[s]) {
                const auto b = static_cast<std::size_t>(
                        std::upper_bound(splitters.begin(), splitters.end(), symbol) - splitters.begin());
                parts[s][b].push_back(std::move(symbol));
            }
            std::vector<std::string>().swap(source[s]);
        });
        std::vector<std::vector<std::string>> bucket(buckets);
        runTasks(buckets, [&](std::size_t b) {
            for (std::size_t s = 0; s < shardCount; ++s) {
                for (auto& symbol : parts[s][b]) {
                    // drop symbols the program already has (string constants)
                    if (!symbols.weakContains(symbol)) {
                        bucket[b].push_back(std::move(symbol));
                    }
                }
                std::vector<std::string>().swap(parts[s][b]);
            }
            std::sort(bucket[b].begin(), bucket[b].end());
        });
        const auto tSorted = Clock::now();
        std::vector<std::size_t> offset(buckets + 1, 0);
        for (std::size_t b = 0; b < buckets; ++b) {
            offset[b + 1] = offset[b] + bucket[b].size();
        }
        const std::size_t first = symbols.reserveIndices(offset[buckets]);
        runTasks(buckets, [&](std::size_t b) {
            for (std::size_t k = 0; k < bucket[b].size(); ++k) {
                symbols.insertAt(first + offset[b] + k, bucket[b][k]);
            }
            std::vector<std::string>().swap(bucket[b]);
        });
        const std::size_t interned = offset[buckets];
        std::lock_guard<std::mutex> lock(statsMutex);
        preinternTime = seconds(t0);
        preinternCollect = std::chrono::duration<double>(tCollected - t0).count();
        preinternSort = std::chrono::duration<double>(tSorted - tCollected).count();
        preinternSymbols = interned;
        preinternCpu = processCpu() - cpu0;
        preinternTeam = pool->size();
        // evaluation waits for this pass: count it as load wait
        loadWait += preinternTime;
    }

    /**
     * Sharded pre-interning (default; SOUFFLE_PREINTERN=locked or compile-time
     * SOUFFLE_PREINTERN_SHARDED=0: the locked collector of before). Same symbols and ids as
     * the locked collector: the input symbols get consecutive ids in byte order.
     * - collect: the loads' readers put the symbols into a ShardedSymbolCollector (lock-free,
     *   one hash per symbol occurrence, see there);
     * - the rest runs on a team sized to the number of symbols (one thread per
     *   SOUFFLE_PREINTERN_GRAIN symbols, default 200000; at most the IO threads), not on all
     *   IO threads: with all 64 threads the insert took as long as with 16, and all threads
     *   kept spinning on shared counters and cache lines. Each team thread owns a range of
     *   the collector's buckets (a hash partition) and takes its symbols out without locks;
     *   sample sort by bytes; each thread inserts its sorted buckets at their final ids with
     *   the hash from the collector, and the table's size is counted once at the end.
     */
    void preinternSharded(SymbolTableImpl& symbols, RecordTable& records) {
        using Node = ShardedSymbolCollector::Node;
        const auto t0 = Clock::now();
        const double cpu0 = processCpu();
        std::size_t inputBytes = 0;
        for (auto& load : pendingLoads) {
            inputBytes += load.size;
        }
        auto collector = std::make_unique<ShardedSymbolCollector>(inputBytes);
        std::vector<IOPool::TaskPtr> tasks;
        for (auto& load : pendingLoads) {
            tasks.push_back(pool->submit([&collector, &records, d = load.directives]() {
                DiscardRelation discard;
                IOSystem::getInstance().getReader(d, *collector, records)->readAll(discard);
            }));
        }
        for (auto& task : tasks) {
            pool->wait(task);  // errors are reported by the real load
        }
        const auto tCollected = Clock::now();
        const std::size_t collected = collector->size();
        const std::size_t team = std::clamp<std::size_t>((collected + preinternGrain() - 1) / preinternGrain(), 1, pool->size());
        // take the symbols out: thread t owns buckets [t*B/team, (t+1)*B/team); drop the
        // symbols the program already has (string constants)
        struct Entry {
            std::string_view symbol;
            std::size_t hash;
            bool operator<(const Entry& other) const {
                return symbol < other.symbol;
            }
        };
        const std::size_t B = collector->bucketsCount();
        std::vector<std::vector<Entry>> source(team);
        runTeam(team, team, [&](std::size_t t) {
            auto& out = source[t];
            out.reserve(collected / team + collected / (8 * team) + 16);
            for (std::size_t b = t * B / team, e = (t + 1) * B / team; b < e; ++b) {
                for (const Node* n = collector->head(b); n != nullptr; n = n->next) {
                    if (!symbols.weakContainsHashed(n->hash, n->view())) {
                        out.push_back({n->view(), n->hash});
                    }
                }
            }
        });
        // sample sort: splitters from a sample, each thread moves its entries to the buckets,
        // the buckets are sorted
        const std::size_t bucketCount = 8 * team;
        std::vector<Entry> splitters;
        {
            std::vector<Entry> sample;
            for (auto& part : source) {
                for (std::size_t k = 0; k < part.size(); k += 997) {
                    sample.push_back(part[k]);
                }
            }
            std::sort(sample.begin(), sample.end());
            for (std::size_t i = 1; i < bucketCount && !sample.empty(); ++i) {
                splitters.push_back(sample[i * sample.size() / bucketCount]);
            }
        }
        const std::size_t buckets = splitters.size() + 1;
        std::vector<std::vector<std::vector<Entry>>> parts(team, std::vector<std::vector<Entry>>(buckets));
        runTeam(team, team, [&](std::size_t t) {
            for (const Entry& entry : source[t]) {
                const auto b = static_cast<std::size_t>(
                        std::upper_bound(splitters.begin(), splitters.end(), entry) - splitters.begin());
                parts[t][b].push_back(entry);
            }
            std::vector<Entry>().swap(source[t]);
        });
        std::vector<std::vector<Entry>> bucket(buckets);
        runTeam(team, buckets, [&](std::size_t b) {
            std::size_t n = 0;
            for (std::size_t t = 0; t < team; ++t) {
                n += parts[t][b].size();
            }
            bucket[b].reserve(n);
            for (std::size_t t = 0; t < team; ++t) {
                bucket[b].insert(bucket[b].end(), parts[t][b].begin(), parts[t][b].end());
                std::vector<Entry>().swap(parts[t][b]);
            }
            std::sort(bucket[b].begin(), bucket[b].end());
        });
        const auto tSorted = Clock::now();
        std::vector<std::size_t> offset(buckets + 1, 0);
        for (std::size_t b = 0; b < buckets; ++b) {
            offset[b + 1] = offset[b] + bucket[b].size();
        }
        const std::size_t first = symbols.reserveIndices(offset[buckets]);
        std::atomic<std::size_t> inserted{0};
        runTeam(team, buckets, [&](std::size_t b) {
            std::size_t n = 0;
            for (std::size_t k = 0; k < bucket[b].size(); ++k) {
                n += symbols.insertAtHashed(first + offset[b] + k, bucket[b][k].hash, bucket[b][k].symbol) ? 1 : 0;
            }
            inserted += n;
            std::vector<Entry>().swap(bucket[b]);
        });
        symbols.noteInserted(inserted.load());
        collector.reset();
        std::lock_guard<std::mutex> lock(statsMutex);
        preinternTime = seconds(t0);
        preinternCollect = std::chrono::duration<double>(tCollected - t0).count();
        preinternSort = std::chrono::duration<double>(tSorted - tCollected).count();
        preinternSymbols = offset[buckets];
        preinternCpu = processCpu() - cpu0;
        preinternTeam = team;
        loadWait += preinternTime;
    }

    /** SOUFFLE_PREINTERN=locked: the locked symbol collector of before (also compile-time SOUFFLE_PREINTERN_SHARDED=0). */
    static bool shardedPreintern() {
#if defined(SOUFFLE_PREINTERN_SHARDED) && SOUFFLE_PREINTERN_SHARDED == 0
        return false;
#else
        static const bool on = []() {
            const char* v = std::getenv("SOUFFLE_PREINTERN");
            return v == nullptr || std::string(v) != "locked";
        }();
        return on;
#endif
    }

    /** Symbols per thread of the sharded pre-interning team (SOUFFLE_PREINTERN_GRAIN, default 200000). */
    static std::size_t preinternGrain() {
        static const std::size_t grain = []() {
            const char* v = std::getenv("SOUFFLE_PREINTERN_GRAIN");
            const std::size_t g = v != nullptr ? static_cast<std::size_t>(std::strtoull(v, nullptr, 10)) : 0;
            return g > 0 ? g : std::size_t(200000);
        }();
        return grain;
    }

    /** User + system CPU seconds of the process so far. */
    static double processCpu() {
#ifdef _WIN32
        return 0;
#else
        struct rusage ru;
        if (::getrusage(RUSAGE_SELF, &ru) != 0) {
            return 0;
        }
        return ru.ru_utime.tv_sec + ru.ru_stime.tv_sec + 1e-6 * (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec);
#endif
    }

    /** Run f(0..n-1) on `team` pool tasks (each takes the next index) and wait for them. */
    template <typename F>
    void runTeam(std::size_t team, std::size_t n, F&& f) {
        std::atomic<std::size_t> next{0};
        runTasks(std::min(team, n), [&](std::size_t) {
            for (std::size_t i = next++; i < n; i = next++) {
                f(i);
            }
        });
    }

    static bool envFlag(const char* name) {
        const char* v = std::getenv(name);
        return v != nullptr && *v != '\0' && std::string(v) != "0";
    }

    static double seconds(Clock::time_point t0) {
        return std::chrono::duration<double>(Clock::now() - t0).count();
    }

    void addTime(double& counter, Clock::time_point t0) {
        std::lock_guard<std::mutex> lock(statsMutex);
        counter += seconds(t0);
    }

    void noteLoad(Clock::time_point t0, const std::string& relName = "") {
        const auto now = Clock::now();
        std::lock_guard<std::mutex> lock(statsMutex);
        ++loadCount;
        const double took = std::chrono::duration<double>(now - t0).count();
        loadBusy += took;
        if (!relName.empty()) {
            loadTimes.emplace_back(took, relName);
        }
        const double at = std::chrono::duration<double>(now - startTime).count();
        if (statsLevel >= 3 && !relName.empty()) {
            std::fprintf(stderr, "io-load: %s start=%.3f end=%.3f\n", relName.c_str(), at - took, at);
        }
        if (at > loadsDoneAt) {
            loadsDoneAt = at;
        }
    }

    void noteStoreError(const std::string& msg) {
        std::lock_guard<std::mutex> lock(errorMutex);
        if (!hasStoreError) {
            hasStoreError = true;
            storeError = msg;
        }
    }

public:
    /**
     * Print an error message and exit with EXIT_FAILURE, as a failed load or store
     * did before parallel IO, after stopping queued IO tasks.
     */
    [[noreturn]] void exitWithError(const std::string& msg) {
        fail(msg);
    }

private:
    [[noreturn]] void fail(const std::string& msg) {
        std::cerr << msg;
        std::cerr.flush();
        // drop queued IO tasks and let running ones finish before exit() runs static destructors
        if (pool) {
            pool->cancelQueued();
        }
        pool.reset();
        std::exit(EXIT_FAILURE);
    }

    void printStats() {
        if (!statsEnabled) {
            return;
        }
        std::lock_guard<std::mutex> lock(statsMutex);
        char buf[512];
        std::snprintf(buf, sizeof(buf),
                "io-stats: io-jobs=%zu loads=%zu load-busy=%.3f load-wait=%.3f loads-done-at=%.3f "
                "stores=%zu store-busy=%.3f store-wait=%.3f final-wait=%.3f total=%.3f\n",
                ioJobs, loadCount, loadBusy, loadWait, loadsDoneAt, storeCount, storeBusy, storeWait,
                finalWait, seconds(startTime));
        std::cerr << buf;
        if (preinternSymbols > 0) {
            std::snprintf(buf, sizeof(buf),
                    "io-stats: preintern symbols=%zu time=%.3f (collect %.3f, sort %.3f, insert %.3f) cpu=%.3f team=%zu\n",
                    preinternSymbols, preinternTime, preinternCollect, preinternSort,
                    preinternTime - preinternCollect - preinternSort, preinternCpu, preinternTeam);
            std::cerr << buf;
        }
        if (statsLevel >= 2) {
            // the slowest loads (SOUFFLE_IO_STATS=2)
            std::sort(loadTimes.rbegin(), loadTimes.rend());
            for (std::size_t i = 0; i < loadTimes.size() && i < 5; ++i) {
                std::snprintf(buf, sizeof(buf), "io-stats: load %s %.3f\n", loadTimes[i].second.c_str(),
                        loadTimes[i].first);
                std::cerr << buf;
            }
            // the slowest stores, with the times they were queued, started and done (seconds since start)
            std::sort(storeTimes.begin(), storeTimes.end(), [](const StoreTime& x, const StoreTime& y) {
                return x.done - x.started > y.done - y.started;
            });
            for (std::size_t i = 0; i < storeTimes.size() && i < 8; ++i) {
                const auto& st = storeTimes[i];
                std::snprintf(buf, sizeof(buf), "io-stats: store %s queued %.3f started %.3f done %.3f\n",
                        st.name.c_str(), st.queued, st.started, st.done);
                std::cerr << buf;
            }
        }
    }

    std::unique_ptr<IOPool> pool;
    std::size_t ioJobs = 1;
    std::map<std::size_t, std::pair<std::shared_ptr<WriteStream>, Directives>> streams;
    std::map<std::size_t, std::pair<IOPool::TaskPtr, std::string>> loads;
    std::map<const void*, std::vector<IOPool::TaskPtr>> relTasks;
    std::map<std::string, IOPool::TaskPtr> pathTasks;
    std::vector<IOPool::TaskPtr> stores;
    std::set<std::string> storeTargets;
    std::set<std::size_t> prefetchedIds;
    /** Relations with a queued load (at most one load per relation is queued, see prefetch()). */
    std::set<const void*> prefetchedRels;
    std::vector<PendingLoad> pendingLoads;

    std::mutex errorMutex;
    bool hasStoreError = false;
    std::string storeError;

    Clock::time_point startTime;
    const bool statsEnabled;
    const int statsLevel;
    std::vector<std::pair<double, std::string>> loadTimes;
    struct StoreTime {
        double queued, started, done;
        std::string name;
    };
    std::vector<StoreTime> storeTimes;
    std::mutex statsMutex;
    std::size_t loadCount = 0;
    std::size_t storeCount = 0;
    double loadBusy = 0;
    double loadWait = 0;
    double loadsDoneAt = 0;
    double storeBusy = 0;
    double storeWait = 0;
    double finalWait = 0;
    double preinternTime = 0;
    double preinternCollect = 0;
    double preinternSort = 0;
    std::size_t preinternSymbols = 0;
    double preinternCpu = 0;
    std::size_t preinternTeam = 0;
};

}  // namespace souffle
