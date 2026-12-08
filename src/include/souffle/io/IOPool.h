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
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace souffle {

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

    /**
     * Nice value of IO threads: SOUFFLE_IO_NICE if set, otherwise 19 with streamed outputs
     * (SOUFFLE_STREAM_OUTPUT=1, where IO threads work while evaluation runs and should only
     * use the CPU time evaluation leaves idle), otherwise 0 (unchanged).
     */
    static int threadNice() {
        static const int nice = []() {
            if (const char* v = std::getenv("SOUFFLE_IO_NICE")) {
                return std::atoi(v);
            }
            const char* stream = std::getenv("SOUFFLE_STREAM_OUTPUT");
            return stream != nullptr && *stream != '\0' && std::string(stream) != "0" ? 19 : 0;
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

    /** The pool of the calling thread if it is a worker thread, otherwise nullptr. */
    static IOPool*& current() {
        static thread_local IOPool* pool = nullptr;
        return pool;
    }

private:
    void workerLoop(std::size_t lane) {
        // IO threads use all CPUs of the process, not only the evaluation threads' L3 groups
        souffle::placement::restoreProcessMask();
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
