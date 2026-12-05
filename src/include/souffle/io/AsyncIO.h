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
 * of the same program. Stores to the same file are kept in program order.
 *
 * With io-jobs <= 1 nothing here is used and IO runs as before.
 * SOUFFLE_IO_STATS=1 prints timing totals to stderr at the end of the run.
 *
 ***********************************************************************/

#pragma once

#include "souffle/io/IOPool.h"
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <sys/stat.h>

namespace souffle {

class AsyncIO {
public:
    using Directives = std::map<std::string, std::string>;

    AsyncIO()
            : startTime(Clock::now()), statsEnabled(envFlag("SOUFFLE_IO_STATS")),
              statsLevel(statsEnabled ? std::atoi(std::getenv("SOUFFLE_IO_STATS")) : 0) {}

    AsyncIO(const AsyncIO&) = delete;
    AsyncIO& operator=(const AsyncIO&) = delete;

    ~AsyncIO() {
        pool.reset();
    }

    /**
     * Number of IO threads: `requested` if positive, otherwise the SOUFFLE_IO_JOBS
     * environment variable, otherwise 1. Always 1 without OpenMP, because the
     * symbol table is then not thread-safe.
     */
    static std::size_t resolveJobs(std::size_t requested) {
#ifdef IS_PARALLEL
        if (requested > 0) {
            return requested;
        }
        if (const char* env = std::getenv("SOUFFLE_IO_JOBS")) {
            char* end = nullptr;
            const long n = std::strtol(env, &end, 10);
            if (end != env && *end == '\0' && n > 0) {
                return static_cast<std::size_t>(n);
            }
        }
        return 1;
#else
        (void)requested;
        return 1;
#endif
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
     * @return true if queued; then the load statement must call finishLoad(id).
     */
    bool prefetch(std::size_t id, const void* rel, const Directives& d, std::function<void()> fn,
            const std::string& relName) {
        if (!enabled() || !deferrable(d) || storeTargets.count(targetPath(d, true)) > 0 ||
                !prefetchedIds.insert(id).second) {
            return false;
        }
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
        pendingLoads.push_back({fileSize(targetPath(d, true)), pendingLoads.size(), task});
        loads[id] = std::make_pair(task, relName);
        relTasks[rel].push_back(task);
        return true;
    }

    /**
     * Queue the loads registered by prefetch(): biggest input files first, so that the
     * longest loads do not start last (SOUFFLE_IO_ORDER=program keeps program order).
     */
    void startPrefetched() {
        if (pendingLoads.empty()) {
            return;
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
        auto task = pool->submit([this, fn = std::move(fn)]() {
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
        });
        relTasks[rel].push_back(task);
        pathTasks[path] = task;
        stores.push_back(task);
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
    static std::string targetPath(const Directives& d, bool input) {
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
    };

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
        if (statsLevel >= 2) {
            // the slowest loads (SOUFFLE_IO_STATS=2)
            std::sort(loadTimes.rbegin(), loadTimes.rend());
            for (std::size_t i = 0; i < loadTimes.size() && i < 5; ++i) {
                std::snprintf(buf, sizeof(buf), "io-stats: load %s %.3f\n", loadTimes[i].second.c_str(),
                        loadTimes[i].first);
                std::cerr << buf;
            }
        }
    }

    std::unique_ptr<IOPool> pool;
    std::size_t ioJobs = 1;
    std::map<std::size_t, std::pair<IOPool::TaskPtr, std::string>> loads;
    std::map<const void*, std::vector<IOPool::TaskPtr>> relTasks;
    std::map<std::string, IOPool::TaskPtr> pathTasks;
    std::vector<IOPool::TaskPtr> stores;
    std::set<std::string> storeTargets;
    std::set<std::size_t> prefetchedIds;
    std::vector<PendingLoad> pendingLoads;

    std::mutex errorMutex;
    bool hasStoreError = false;
    std::string storeError;

    Clock::time_point startTime;
    const bool statsEnabled;
    const int statsLevel;
    std::vector<std::pair<double, std::string>> loadTimes;
    std::mutex statsMutex;
    std::size_t loadCount = 0;
    std::size_t storeCount = 0;
    double loadBusy = 0;
    double loadWait = 0;
    double loadsDoneAt = 0;
    double storeBusy = 0;
    double storeWait = 0;
    double finalWait = 0;
};

}  // namespace souffle
