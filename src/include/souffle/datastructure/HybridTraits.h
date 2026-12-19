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

#include <type_traits>
#include <utility>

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

}  // namespace souffle::hybrid
