/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file HybridTraits.h
 *
 * Detection of adaptive set-layout relations (Hybrid.h) for the bulk insert paths.
 *
 ***********************************************************************/

#pragma once

#include "souffle/utility/Iteration.h"
#include <algorithm>
#include <cstddef>
#include <iterator>
#include <type_traits>
#include <utility>
#include <vector>

namespace souffle::hybrid {

/** Detection of adaptive relations (a member hybridMerge(src)). */
template <class Rel, class Src, class = void>
struct IsAdaptive : std::false_type {};
template <class Rel, class Src>
struct IsAdaptive<Rel, Src, std::void_t<decltype(std::declval<Rel&>().hybridMerge(std::declval<const Src&>()))>>
        : std::true_type {};

template <class Rel, class = void>
struct HasSlOn : std::false_type {};
template <class Rel>
struct HasSlOn<Rel, std::void_t<decltype(std::declval<const Rel&>().slOn())>> : std::true_type {};

/** Followers of burst set layout (Hybrid.h): @new/@delta relations of an adaptive relation. */
template <class Rel, class = void>
struct IsFollower : std::false_type {};
template <class Rel>
struct IsFollower<Rel, std::void_t<decltype(Rel::HybFollower)>> : std::integral_constant<bool, Rel::HybFollower> {};

/** True if rel is an adaptive relation that has switched to set layout. */
template <class Rel>
inline bool slOn(const Rel& rel) {
    if constexpr (HasSlOn<Rel>::value) {
        return rel.slOn();
    } else {
        (void)rel;
        return false;
    }
}

/** Tuples of some vectors (e.g. insert-buffer lanes) as a merge source: size, partition, iteration. */
template <class Tuple>
struct VecSource {
    std::vector<std::pair<const Tuple*, const Tuple*>> parts;
    std::size_t n = 0;

    void add(const std::vector<Tuple>& v) {
        constexpr std::size_t C = std::size_t(1) << 16;
        for (std::size_t b = 0; b < v.size(); b += C) {
            parts.emplace_back(v.data() + b, v.data() + std::min(v.size(), b + C));
        }
        n += v.size();
    }
    std::size_t size() const {
        return n;
    }
    std::vector<range<const Tuple*>> partition() const {
        std::vector<range<const Tuple*>> res;
        res.reserve(parts.size());
        for (const auto& p : parts) res.emplace_back(p.first, p.second);
        return res;
    }

    class iterator {
    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = Tuple;
        using difference_type = std::ptrdiff_t;
        using pointer = const Tuple*;
        using reference = const Tuple&;
        iterator(const VecSource* s, std::size_t p) : s(s), p(p) {
            skip();
        }
        const Tuple& operator*() const {
            return *cur;
        }
        iterator& operator++() {
            if (++cur == s->parts[p].second) {
                p++;
                skip();
            }
            return *this;
        }
        bool operator==(const iterator& o) const {
            return p == o.p && (p == s->parts.size() || cur == o.cur);
        }
        bool operator!=(const iterator& o) const {
            return !(*this == o);
        }

    private:
        void skip() {
            while (p < s->parts.size() && s->parts[p].first == s->parts[p].second) p++;
            cur = p < s->parts.size() ? s->parts[p].first : nullptr;
        }
        const VecSource* s;
        std::size_t p;
        const Tuple* cur = nullptr;
    };
    iterator begin() const {
        return iterator(this, 0);
    }
    iterator end() const {
        return iterator(this, parts.size());
    }
};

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

}  // namespace souffle::hybrid
