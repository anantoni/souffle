/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file IOPool.h
 *
 * A small thread pool for parallel IO (--io-jobs).
 *
 * Each worker thread gets its own lane in the concurrent symbol and record
 * tables (see ioThreadLane() in ParallelUtil.h), placed after the lanes of
 * the OpenMP evaluation threads, so IO threads never share a lane with an
 * evaluation thread.
 *
 * Two queues: "normal" tasks (one relation load or store) and "urgent" tasks
 * (one block of a relation being formatted). Workers take urgent tasks first.
 * A worker that waits for a task helps with urgent tasks meanwhile, so a
 * relation task waiting for its own block tasks cannot deadlock the pool.
 * Urgent tasks never wait.
 *
 ***********************************************************************/

#pragma once

#include "souffle/utility/ParallelUtil.h"
#include "souffle/utility/ThreadPlacement.h"
#include <cstddef>
#include <cstdlib>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#ifdef __linux__
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace souffle {

/**
 * Bytes of IO blocks in flight (read or copied, being parsed or formatted, waiting to be
 * inserted or written) of all block loads and stores of the process together. Each load or
 * store may always hold OWN blocks; beyond that a block is charged its (estimated) size and
 * waits, or the caller first finishes its own oldest block, while the total is over the limit.
 * Without it each load and store kept up to 2 * pool size + 2 blocks: for a pool of 16 threads
 * the loads at the start held several GB of 4 MB input blocks, and one store of rows with long
 * symbols held over 1 GB of formatted text. With large OS pages (mimalloc) that memory, freed
 * on the IO threads, mostly stays resident for the rest of the run.
 * SOUFFLE_IO_BLOCK_BUDGET_MB: the limit in MiB (default 256); 0 = no shared limit (old
 * behaviour: only the per-load and per-store limit of 2 * pool size + 2 blocks).
 */
class IOBlockBudget {
public:
    static constexpr std::size_t OWN = 2;

    static IOBlockBudget& instance() {
        static IOBlockBudget budget;
        return budget;
    }

    /** The limit in bytes; 0 = no shared limit. */
    static std::size_t limit() {
        static const std::size_t bytes = []() -> std::size_t {
            const char* v = std::getenv("SOUFFLE_IO_BLOCK_BUDGET_MB");
            const long mb = v != nullptr && *v != '\0' ? std::atol(v) : 256;
            return mb > 0 ? static_cast<std::size_t>(mb) << 20 : 0;
        }();
        return bytes;
    }

    /** Charge n bytes if they fit (true). */
    bool tryAcquire(std::size_t lim, std::size_t n) {
        std::lock_guard<std::mutex> lock(mutex);
        if (fits(lim, n)) {
            used += n;
            return true;
        }
        return false;
    }

    /** Wait until n bytes fit (true, charged) or until stop() holds (false, nothing charged). */
    template <typename P>
    bool acquireOr(std::size_t lim, std::size_t n, P stop) {
        std::unique_lock<std::mutex> lock(mutex);
        changed.wait(lock, [&] { return fits(lim, n) || stop(); });
        if (fits(lim, n)) {
            used += n;
            return true;
        }
        return false;
    }

    void release(std::size_t n) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            used -= n;
        }
        changed.notify_all();
    }

    /** Wake the waiters after a change of their stop condition. */
    void poke() {
        { std::lock_guard<std::mutex> lock(mutex); }
        changed.notify_all();
    }

private:
    bool fits(std::size_t lim, std::size_t n) const {
        return used == 0 || used + n <= lim;
    }

    std::mutex mutex;
    std::condition_variable changed;
    std::size_t used = 0;
};

class IOPool {
public:
    class Task {
    public:
        /** Exception thrown by the task, if any. Only valid once the task has finished. */
        std::exception_ptr error() const {
            return err;
        }

    private:
        friend class IOPool;
        std::function<void()> fn;
        bool finished = false;
        std::exception_ptr err;
    };
    using TaskPtr = std::shared_ptr<Task>;

    /** Start `threads` worker threads; worker i uses symbol/record table lane `firstLane + i`. */
    IOPool(std::size_t threads, std::size_t firstLane) {
        for (std::size_t i = 0; i < threads; ++i) {
            workers.emplace_back([this, lane = firstLane + i]() { workerLoop(lane); });
        }
    }

    IOPool(const IOPool&) = delete;
    IOPool& operator=(const IOPool&) = delete;

    /** Run all queued tasks, then stop the workers. */
    ~IOPool() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
        }
        changed.notify_all();
        for (auto& worker : workers) {
            worker.join();
        }
    }

    std::size_t size() const {
        return workers.size();
    }

    /** Queue a task. Urgent tasks run before normal ones and must never wait for other tasks. */
    TaskPtr submit(std::function<void()> fn, bool urgent = false) {
        auto task = makeTask(std::move(fn));
        enqueue(task, urgent);
        return task;
    }

    /** Create a task without queueing it (see enqueue()). Do not wait for it before it is queued. */
    static TaskPtr makeTask(std::function<void()> fn) {
        auto task = std::make_shared<Task>();
        task->fn = std::move(fn);
        return task;
    }

    /** Queue a task made by makeTask(). */
    void enqueue(const TaskPtr& task, bool urgent = false) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            (urgent ? urgentQueue : normalQueue).push_back(task);
        }
        changed.notify_all();
    }

    /** Drop queued normal tasks that have not started (used before exiting on an error). */
    void cancelQueued() {
        std::deque<TaskPtr> dropped;
        {
            std::lock_guard<std::mutex> lock(mutex);
            dropped.swap(normalQueue);
            for (auto& task : dropped) {
                task->finished = true;
                task->err = std::make_exception_ptr(std::runtime_error("cancelled"));
            }
        }
        changed.notify_all();
    }

    /** True if the task has finished. */
    bool finished(const TaskPtr& task) const {
        std::lock_guard<std::mutex> lock(mutex);
        return task->finished;
    }

    /**
     * Wait until the task has finished. When called from a worker of this pool,
     * run urgent tasks while waiting.
     */
    void wait(const TaskPtr& task) {
        const bool help = (current() == this);
        std::unique_lock<std::mutex> lock(mutex);
        while (!task->finished) {
            if (help && !urgentQueue.empty()) {
                TaskPtr other = std::move(urgentQueue.front());
                urgentQueue.pop_front();
                lock.unlock();
                run(other);
                lock.lock();
                continue;
            }
            changed.wait(lock);
        }
    }

    /**
     * True unless SOUFFLE_IO_BLOCKS=0: split one relation into blocks that are
     * parsed/formatted in parallel (off: one thread per relation; for measurements).
     */
    static bool blocksEnabled() {
        static const bool enabled = []() {
            const char* v = std::getenv("SOUFFLE_IO_BLOCKS");
            return v == nullptr || std::string(v) != "0";
        }();
        return enabled;
    }

    /** Nice value of IO threads: SOUFFLE_IO_NICE if set, otherwise 0 (unchanged). */
    static int threadNice() {
        static const int nice = []() {
            const char* v = std::getenv("SOUFFLE_IO_NICE");
            return v != nullptr ? std::atoi(v) : 0;
        }();
        return nice;
    }

    /** Lower the priority of the calling thread to threadNice() (Linux: per thread). */
    static void lowerThreadPriority() {
#ifdef __linux__
        if (const int nice = threadNice(); nice > 0) {
            ::setpriority(PRIO_PROCESS, static_cast<id_t>(::syscall(SYS_gettid)), nice);
        }
#endif
    }

#ifdef __linux__
    /**
     * CPUs of the IO threads (SOUFFLE_IO_CPUS, a list like "0-31,64"); empty if unset or
     * invalid. IO threads may then run on other or more CPUs than evaluation (taskset): with
     * it, --io-jobs is capped by this list instead of the process's affinity mask, and the
     * IO threads (and the threads they start, e.g. bulk inserts) are bound to it.
     */
    static const cpu_set_t* ioCpus(std::size_t* count = nullptr) {
        static const std::pair<bool, cpu_set_t> set = []() {
            cpu_set_t mask;
            CPU_ZERO(&mask);
            const char* v = std::getenv("SOUFFLE_IO_CPUS");
            if (v == nullptr || *v == '\0') {
                return std::make_pair(false, mask);
            }
            const std::string text(v);
            std::size_t pos = 0;
            while (pos < text.size()) {
                std::size_t end = text.find(',', pos);
                if (end == std::string::npos) {
                    end = text.size();
                }
                const std::string item = text.substr(pos, end - pos);
                pos = end + 1;
                char* rest = nullptr;
                const long a = std::strtol(item.c_str(), &rest, 10);
                long b = a;
                if (rest == item.c_str() || a < 0) {
                    return std::make_pair(false, mask);
                }
                if (*rest == '-') {
                    const char* from = rest + 1;
                    b = std::strtol(from, &rest, 10);
                    if (rest == from || b < a) {
                        return std::make_pair(false, mask);
                    }
                }
                if (*rest != '\0' || b >= CPU_SETSIZE) {
                    return std::make_pair(false, mask);
                }
                for (long c = a; c <= b; ++c) {
                    CPU_SET(static_cast<int>(c), &mask);
                }
            }
            return std::make_pair(CPU_COUNT(&mask) > 0, mask);
        }();
        if (count != nullptr) {
            *count = set.first ? static_cast<std::size_t>(CPU_COUNT(&set.second)) : 0;
        }
        return set.first ? &set.second : nullptr;
    }
#endif

    /** The pool of the calling thread if it is a worker thread, otherwise nullptr. */
    static IOPool*& current() {
        static thread_local IOPool* pool = nullptr;
        return pool;
    }

private:
    void workerLoop(std::size_t lane) {
        // IO threads use all CPUs of the process, not only the evaluation threads' L3 groups
        souffle::placement::restoreProcessMask();
#ifdef __linux__
        if (const cpu_set_t* cpus = ioCpus()) {
            sched_setaffinity(0, sizeof(cpu_set_t), cpus);
        }
#endif
        lowerThreadPriority();
#ifdef IS_PARALLEL
        ioThreadLane() = static_cast<std::ptrdiff_t>(lane);
#else
        (void)lane;
#endif
        current() = this;
        std::unique_lock<std::mutex> lock(mutex);
        while (true) {
            if (!urgentQueue.empty() || !normalQueue.empty()) {
                auto& queue = urgentQueue.empty() ? normalQueue : urgentQueue;
                TaskPtr task = std::move(queue.front());
                queue.pop_front();
                lock.unlock();
                run(task);
                lock.lock();
                continue;
            }
            if (stopping) {
                break;
            }
            changed.wait(lock);
        }
    }

    void run(const TaskPtr& task) {
        std::exception_ptr err;
        try {
            task->fn();
        } catch (...) {
            err = std::current_exception();
        }
        task->fn = nullptr;  // release captured state
        {
            std::lock_guard<std::mutex> lock(mutex);
            task->err = err;
            task->finished = true;
        }
        changed.notify_all();
    }

    mutable std::mutex mutex;
    std::condition_variable changed;
    std::deque<TaskPtr> urgentQueue;
    std::deque<TaskPtr> normalQueue;
    bool stopping = false;
    std::vector<std::thread> workers;
};

}  // namespace souffle
