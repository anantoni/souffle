/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026 The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file Reaper.h
 *
 * Background frees of memory that nothing references any more. A souffle::bulk::ClearGroup (the
 * purges of relations no later statement reads, or clears of relations refilled later) opens a
 * scope; a big B-tree cleared inside it detaches its nodes and posts them here, in subtrees, so the
 * team does not wait for the deletes (kafka-ci, 64 threads: two groups of 210 and more clears, about
 * 0.5 s of wall time with 4.7 thread-s of deletes, mostly frees of nodes other threads allocated).
 *
 *   SOUFFLE_ASYNC_FREE_SCOPE=group  only clears inside a ClearGroup (default: also single purges of big
 *                          trees, btree::clearParallel outside a parallel region)
 *   SOUFFLE_ASYNC_FREE_LOG=1  print each post and each time the queue runs empty (diagnosis)
 *   SOUFFLE_ASYNC_FREE=0   off: clears free their nodes at once, as before
 *   SOUFFLE_ASYNC_FREE=n   n background threads (default: one per 16 threads, 1 to 4; 0 for one thread)
 *
 * Work still queued at exit is dropped (the process ends); the item being deleted is finished.
 *
 ***********************************************************************/

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#ifdef _OPENMP
#include <omp.h>
#endif

namespace souffle::reaper {

/** Background threads (0 = off), from SOUFFLE_ASYNC_FREE. */
inline std::size_t threads() {
    static const std::size_t n = [] {
        const char* e = std::getenv("SOUFFLE_ASYNC_FREE");
        if (e != nullptr) {
            return static_cast<std::size_t>(std::strtoull(e, nullptr, 10));
        }
#ifdef _OPENMP
        // one per 16 threads of the team, at most 4: the deletes take cores from the next statements;
        // none for a program run on one thread
        const int t = omp_get_max_threads();
        return t < 2 ? std::size_t(0) : static_cast<std::size_t>(std::min(4, std::max(1, t / 16)));
#else
        return std::size_t(0);
#endif
    }();
    return n;
}

/** Depth of the ClearGroup scopes that are open (set by the thread that runs the group). */
inline std::atomic<int>& scopeDepth() {
    static std::atomic<int> d{0};
    return d;
}

/** Whether a clear may post its nodes to the reaper now. */
inline bool inScope() {
    return threads() != 0 && scopeDepth().load(std::memory_order_relaxed) > 0;
}

/**
 * Whether a purge outside of a ClearGroup (btree::clearParallel of a big tree outside a parallel
 * region) also frees in the background (SOUFFLE_ASYNC_FREE_SCOPE=group: only ClearGroups).
 */
inline bool anyPurge() {
    static const bool on = [] {
        const char* e = std::getenv("SOUFFLE_ASYNC_FREE_SCOPE");
        return !(e != nullptr && std::string(e) == "group");
    }();
    return on && threads() != 0;
}

/** RAII: a ClearGroup's clears may free in the background while it lives. */
struct Scope {
    Scope() {
        scopeDepth().fetch_add(1, std::memory_order_relaxed);
    }
    ~Scope() {
        scopeDepth().fetch_sub(1, std::memory_order_relaxed);
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
};

class Reaper {
public:
    static Reaper& get() {
        static Reaper r;
        return r;
    }

    /** Queue the given deletes (each frees one detached subtree). */
    void post(std::vector<std::function<void()>>&& items) {
        if (items.empty()) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(m);
            if (workers.empty()) {
                const std::size_t n = threads();
                for (std::size_t i = 0; i < n; i++) {
                    workers.emplace_back([this] { loop(); });
                }
            }
            if (logOn()) {
                std::fprintf(stderr, "reaper post t=%.3f items=%zu queued=%zu\n", secs(), items.size(), q.size());
            }
            for (auto& f : items) {
                q.push_back(std::move(f));
            }
            busy += items.size();
        }
        cv.notify_all();
    }

    ~Reaper() {
        {
            std::lock_guard<std::mutex> lock(m);
            stop = true;
            q.clear();
        }
        cv.notify_all();
        for (auto& t : workers) {
            t.join();
        }
    }

private:
    Reaper() = default;

    void loop() {
        for (;;) {
            std::function<void()> f;
            {
                std::unique_lock<std::mutex> lock(m);
                cv.wait(lock, [this] { return stop || !q.empty(); });
                if (stop) {
                    return;
                }
                f = std::move(q.front());
                q.pop_front();
            }
            f();
            std::lock_guard<std::mutex> lock(m);
            if (--busy == 0 && logOn()) {
                std::fprintf(stderr, "reaper empty t=%.3f\n", secs());
            }
        }
    }

    static bool logOn() {
        static const bool on = std::getenv("SOUFFLE_ASYNC_FREE_LOG") != nullptr;
        return on;
    }
    static double secs() {
        return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    }

    std::mutex m;
    std::condition_variable cv;
    std::deque<std::function<void()>> q;
    std::vector<std::thread> workers;
    std::size_t busy = 0;  // items queued or running
    bool stop = false;
};

}  // namespace souffle::reaper
