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
        if (sl) {
            new (&s) SI(o.s);
        } else {
            new (&b) BI(o.b);
        }
    }
    Iter& operator=(const Iter& o) {
        if (this != &o) {
            destroy();
            sl = o.sl;
            if (sl) {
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
        if (sl) {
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
        sl->mergeFromAll(btree, incoming);
        switches++;
        if (logOn()) {
            const double s =
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            std::fprintf(stderr,
                    "setlayout-switch %s tuples %zu incoming %zu orders %zu convert+merge %.3f s\n", name,
                    n, inc, orders, s);
        }
    }

    void purge() {
        sl.reset();
    }
};

}  // namespace souffle::hybrid
