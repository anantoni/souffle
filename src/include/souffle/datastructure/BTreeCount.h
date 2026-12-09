/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file BTreeCount.h
 *
 * Support for the exact element count kept by every B-tree (BTree.h, BTreeDelete.h):
 *
 *  - CountBatch: a per-thread batch of counts. Inserts with operation hints add to their
 *    hints, and the hints add the total to the tree once, when destroyed. If a CountBatch is
 *    active on the thread, that total goes into the batch instead, and the batch adds it to
 *    the tree when the batch ends. A parallel loop whose inserts use short-lived hints (one
 *    per insert, e.g. the interpreter) opens one batch per thread, so concurrent inserters
 *    do not touch a shared counter per tuple.
 *
 *  - sizeCheckOn(): the size check. With the environment variable SOUFFLE_CHECK_SIZE=1, or
 *    compiled with -DSOUFFLE_CHECK_SIZE (Debug builds of Souffle), every size() compares the
 *    count with a walk over all nodes and aborts on a mismatch. A mismatch means a size() was read while some inserts
 *    were not yet added (or a write path does not keep the count).
 *
 *  - checkedSize(rel, name): size() of a relation, checking all its B-tree indexes first
 *    when the size check is on; a failure names the relation.
 *
 ***********************************************************************/

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <type_traits>
#include <utility>

namespace souffle {

namespace detail {

/**
 * True if every B-tree size() is checked against a full walk: compiled with -DSOUFFLE_CHECK_SIZE
 * (set for Debug builds of Souffle itself), or the environment variable SOUFFLE_CHECK_SIZE=1.
 * Not tied to NDEBUG: Souffle keeps asserts on in Release builds and in compiled programs.
 */
inline bool sizeCheckOn() {
#ifdef SOUFFLE_CHECK_SIZE
    return true;
#else
    static const bool on = [] {
        const char* e = std::getenv("SOUFFLE_CHECK_SIZE");
        return e != nullptr && e[0] != '\0' && e[0] != '0';
    }();
    return on;
#endif
}

/** Reports a count that differs from the walk over the tree, and aborts. */
[[noreturn]] inline void sizeCheckFailed(
        const char* rel, std::size_t index, const void* tree, std::size_t count, std::size_t walk) {
    std::fprintf(stderr,
            "B-tree size check failed: relation %s index %zu tree %p: count %zu, entries %zu\n",
            rel ? rel : "(unnamed)", index, tree, count, walk);
    std::fflush(stderr);
    std::abort();
}

}  // namespace detail

/**
 * A per-thread batch of B-tree element counts (see the file comment). Batches nest; the
 * innermost one on a thread is active. Must end before any of its trees is read, cleared,
 * swapped or destroyed.
 */
class CountBatch {
public:
    CountBatch() : prev(current()) {
        current() = this;
    }
    ~CountBatch() {
        flush();
        current() = prev;
    }
    CountBatch(const CountBatch&) = delete;
    CountBatch& operator=(const CountBatch&) = delete;

    /** The active batch of this thread, or null. */
    static CountBatch*& current() {
        static thread_local CountBatch* cur = nullptr;
        return cur;
    }

    /** Adds n to the counter, now or when the batch ends. */
    static void add(std::atomic<std::size_t>& counter, std::size_t n) {
        if (CountBatch* b = current()) {
            b->put(counter, n);
        } else {
            counter.fetch_add(n, std::memory_order_relaxed);
        }
    }

    /** Adds all held counts to their counters. */
    void flush() {
        for (std::size_t i = 0; i < used; i++) {
            counters[i]->fetch_add(amounts[i], std::memory_order_relaxed);
        }
        used = 0;
    }

private:
    static constexpr std::size_t slots = 16;
    std::atomic<std::size_t>* counters[slots];
    std::size_t amounts[slots];
    std::size_t used = 0;
    CountBatch* prev;

    void put(std::atomic<std::size_t>& counter, std::size_t n) {
        for (std::size_t i = 0; i < used; i++) {
            if (counters[i] == &counter) {
                amounts[i] += n;
                return;
            }
        }
        if (used == slots) {
            flush();
        }
        counters[used] = &counter;
        amounts[used] = n;
        used++;
    }
};

namespace detail {
template <class T, class = void>
struct hasCheckCount : std::false_type {};
template <class T>
struct hasCheckCount<T, std::void_t<decltype(std::declval<const T&>().checkCount("", std::size_t(0)))>>
        : std::true_type {};
template <class R, class = void>
struct hasCheckCounts : std::false_type {};
template <class R>
struct hasCheckCounts<R, std::void_t<decltype(std::declval<const R&>().checkCounts(""))>> : std::true_type {};
}  // namespace detail

/**
 * The size of a relation. With the size check on, first checks the count of each of the
 * relation's B-tree indexes (types with a checkCounts(name) member) against a full walk.
 */
template <class R>
std::size_t checkedSize(const R& rel, const char* name) {
    if constexpr (detail::hasCheckCounts<R>::value) {
        if (detail::sizeCheckOn()) {
            rel.checkCounts(name);
        }
    }
    return rel.size();
}

}  // namespace souffle
