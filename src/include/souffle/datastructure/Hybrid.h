/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file Hybrid.h
 *
 * Adaptive set layout (docs/set-layout.md, "Adaptive choice"): a B-tree relation that can switch
 * to set layout (SetLayout.h) at a round boundary, once, when its B-tree grows past a size
 * threshold. The generated relation type (synthesiser/Relation.cpp, DirectRelation with
 * candidate keys) keeps all its B-tree members and adds a Holder; every read and write checks
 * the Holder first. Ranges and iterators are Iter: a B-tree iterator or a set-layout iterator.
 *
 * Switch rule, checked at every merge of @new into the relation (souffle::bulk::merge and
 * bulk::Group::merge call hybridMerge): (tuples after the merge) x arity x 4 bytes x (number of
 * B-tree index orders) >= SOUFFLE_SETLAYOUT_SWITCH_GB (default 32; "off" never switches).
 * The relation is converted (all its tuples merged into a new set layout, the B-trees freed)
 * just before that merge, which then goes into the set layout.
 *
 ***********************************************************************/

#pragma once

#include "souffle/datastructure/HybridTraits.h"
#include "souffle/datastructure/SetLayout.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <memory>
#include <new>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace souffle::hybrid {

/** Switch threshold in bytes of B-tree keys (SOUFFLE_SETLAYOUT_SWITCH_GB, default 32, "off" = never). */
inline double switchBytes() {
    static const double v = []() {
        const char* e = std::getenv("SOUFFLE_SETLAYOUT_SWITCH_GB");
        if (e == nullptr) return 32.0 * (1ull << 30);
        if (std::string(e) == "off") return -1.0;
        return std::strtod(e, nullptr) * (1ull << 30);
    }();
    return v;
}

/** Give freed memory back to the OS after a switch, if the allocator is mimalloc (weak symbol). */
extern "C" void mi_collect(bool force) __attribute__((weak));
inline void releaseFreed() {
    static const bool on = []() {
        const char* e = std::getenv("SOUFFLE_SETLAYOUT_SWITCH_COLLECT");
        return e == nullptr || std::string(e) != "0";
    }();
    if (on && mi_collect != nullptr) mi_collect(true);
}

inline bool logOn() {
    static const bool v = std::getenv("SOUFFLE_SETLAYOUT_SWITCH_LOG") != nullptr ||
                          std::getenv("SOUFFLE_SETLAYOUT_TIMES") != nullptr;
    return v;
}

/**
 * Burst set layout (followers). The @new and @delta relations of an adaptive relation are
 * followers: a flush or merge into one that is big (>= SOUFFLE_BURST_SL_MIN_MB of raw tuples,
 * default 1024) while its leader (the main relation) is in set layout, or will switch to it at the
 * merge of these tuples, loads the tuples straight into a set layout of the follower instead of
 * building a B-tree (lanes -> buckets -> sorted runs -> tree). The follower drops it at its next
 * purge. SOUFFLE_BURST_SL=0: off (followers stay B-trees).
 */
inline bool burstOn() {
    static const bool v = []() {
        const char* e = std::getenv("SOUFFLE_BURST_SL");
        return e == nullptr || std::string(e) != "0";
    }();
    return v;
}

inline double burstMinBytes() {
    static const double v = []() {
        const char* e = std::getenv("SOUFFLE_BURST_SL_MIN_MB");
        return (e == nullptr ? 1024.0 : std::strtod(e, nullptr)) * (1ull << 20);
    }();
    return v;
}

/** A B-tree index as a merge source for SetLayoutRelation::mergeFrom (size + partition). */
template <class Ind>
struct IndSource {
    const Ind& ind;
    std::size_t size() const {
        return ind.size();
    }
    auto partition() const {
        return ind.getChunks(400);
    }
    auto begin() const {
        return ind.begin();
    }
    auto end() const {
        return ind.end();
    }
};

/**
 * Iterator over either a B-tree index (BI) or a set layout (SI). One of the two is live,
 * chosen when the range is made; the mode never changes during a scan.
 */
template <class BI, class SI>
class Iter {
public:
    using iterator_category = std::forward_iterator_tag;
    using value_type = typename SI::value_type;
    using difference_type = std::ptrdiff_t;
    using pointer = const value_type*;
    using reference = const value_type&;

    Iter() : b(), sl(false) {}
    Iter(const BI& x) : b(x), sl(false) {}
    Iter(const SI& y) : s(y), sl(true) {}
    Iter(const Iter& o) : sl(o.sl) {
        if (__builtin_expect(sl, 0)) {
            new (&s) SI(o.s);
        } else {
            new (&b) BI(o.b);
        }
    }
    Iter& operator=(const Iter& o) {
        if (this != &o) {
            destroy();
            sl = o.sl;
            if (__builtin_expect(sl, 0)) {
                new (&s) SI(o.s);
            } else {
                new (&b) BI(o.b);
            }
        }
        return *this;
    }
    ~Iter() {
        destroy();
    }

    const value_type& operator*() const {
        if (__builtin_expect(sl, 0)) return *s;
        return *b;
    }
    const value_type* operator->() const {
        return &**this;
    }
    Iter& operator++() {
        if (__builtin_expect(sl, 0)) {
            ++s;
        } else {
            ++b;
        }
        return *this;
    }
    bool operator==(const Iter& o) const {
        if (__builtin_expect(sl, 0)) return s == o.s;
        return b == o.b;
    }
    bool operator!=(const Iter& o) const {
        return !(*this == o);
    }

private:
    void destroy() {
        if (__builtin_expect(sl, 0)) {
            s.~SI();
        } else {
            b.~BI();
        }
    }
    union {
        BI b;
        SI s;
    };
    bool sl;
};

/** A range of the B-tree as a range of Iter. */
template <class It, class BR>
range<It> fromBtree(const BR& r) {
    return range<It>(It(r.begin()), It(r.end()));
}

/** A set-layout range as a range of Iter. */
template <class It, class SR>
range<It> fromSl(const SR& r) {
    return range<It>(It(r.begin()), It(r.end()));
}

/** The set-layout half of an adaptive relation: absent until the switch. */
template <class SL>
struct Holder {
    std::unique_ptr<SL> sl;
    const char* name;
    std::vector<std::size_t> keys;
    std::vector<std::string> searches;
    std::size_t switches = 0;
    /** Followers: the leader's answer to "in set layout after a merge of inc more tuples?" */
    std::function<bool(std::size_t)> lead;

    Holder(const char* name, std::vector<std::size_t> keys, std::vector<std::string> searches)
            : name(name), keys(std::move(keys)), searches(std::move(searches)) {}

    bool on() const {
        return sl != nullptr;
    }

    /** Whether a B-tree of `tuples` tuples of `arity` columns in `orders` index orders passes the threshold. */
    bool wantSwitch(std::size_t tuples, std::size_t arity, std::size_t orders) const {
        const double t = switchBytes();
        if (t < 0) return false;
        return static_cast<double>(tuples) * static_cast<double>(arity) * sizeof(RamDomain) *
                       static_cast<double>(orders) >=
               t;
    }

    /**
     * Make the set layout and fill it, in one round, from the B-tree master index (`btree`) and
     * the tuples of the merge that triggered the switch (`incoming`); logs the switch.
     */
    template <class Src, class In>
    void start(const Src& btree, const In& incoming, std::size_t orders) {
        const auto t0 = std::chrono::steady_clock::now();
        sl = std::make_unique<SL>(name, keys, searches);
        const std::size_t n = btree.size();
        const std::size_t inc = static_cast<std::size_t>(incoming.size());
        sl->fillFrozen(btree, incoming);
        switches++;
        if (logOn()) {
            const double s =
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            std::fprintf(stderr,
                    "setlayout-switch %s tuples %zu incoming %zu orders %zu convert+merge %.3f s\n", name,
                    n, inc, orders, s);
        }
    }

    /** A follower's burst rule: n tuples of `arity` columns, big, and the leader in (or going to) set layout. */
    bool wantBurst(std::size_t n, std::size_t arity) const {
        if (!burstOn() || !lead) return false;
        if (static_cast<double>(n) * static_cast<double>(arity) * sizeof(RamDomain) < burstMinBytes()) return false;
        return lead(n);
    }

    /** Make the set layout of a follower from the sources (all keys frozen at once); logs. */
    template <class... Srcs>
    void fill(const Srcs&... srcs) {
        const auto t0 = std::chrono::steady_clock::now();
        sl = std::make_unique<SL>(name, keys, searches);
        sl->fillFrozen(srcs...);
        switches++;
        if (logOn()) {
            const double s =
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            std::fprintf(stderr, "setlayout-burst %s incoming %zu tuples %zu fill %.3f s\n", name,
                    (static_cast<std::size_t>(srcs.size()) + ...), sl->size(), s);
        }
    }

    void purge() {
        sl.reset();
    }

    // Set-layout paths of the generated members, out of line and cold: a member of the relation
    // type keeps only `if (on) return hyb.f(..);` before its B-tree body, so the B-tree body is
    // inlined as in a plain B-tree relation (an inlined set-layout path made those members too big
    // to inline: spring A-2objH +2.5% CPU with nothing switched).
#define SOUFFLE_HYB_COLD __attribute__((noinline, cold))
    template <class T>
    SOUFFLE_HYB_COLD bool insert(const T& t) {
        return sl->insert(t);
    }
    template <class T>
    SOUFFLE_HYB_COLD bool contains(const T& t) const {
        return sl->contains(t);
    }
    template <class T>
    SOUFFLE_HYB_COLD void containsBatch(const T* ts, std::size_t n, bool* out) const {
        for (std::size_t i = 0; i < n; i++) out[i] = sl->contains(ts[i]);
    }
    SOUFFLE_HYB_COLD std::size_t size() const {
        return sl->size();
    }
    SOUFFLE_HYB_COLD bool empty() const {
        return sl->empty();
    }
    template <class It>
    SOUFFLE_HYB_COLD range<It> scanIt() const {
        return fromSl<It>(sl->scan());
    }
    template <class It, class T>
    SOUFFLE_HYB_COLD range<It> rangeIt(std::size_t route, const T& lower) const {
        return fromSl<It>(sl->range(route, lower));
    }
    template <class It>
    SOUFFLE_HYB_COLD It beginIt() const {
        return It(sl->begin());
    }
    template <class It>
    SOUFFLE_HYB_COLD It endIt() const {
        return It(sl->end());
    }
    template <class It, class T>
    SOUFFLE_HYB_COLD It findIt(const T& t) const {
        for (auto it = sl->begin(); it != sl->end(); ++it) {
            if (*it == t) return It(it);
        }
        return It(sl->end());
    }
    template <class It>
    SOUFFLE_HYB_COLD std::vector<range<It>> partitionIt() const {
        std::vector<range<It>> res;
        for (const auto& r : sl->partition()) res.push_back(fromSl<It>(r));
        return res;
    }
    template <class Src>
    SOUFFLE_HYB_COLD void merge(const Src& src) {
        sl->mergeFrom(src);
    }
#undef SOUFFLE_HYB_COLD
};

}  // namespace souffle::hybrid
