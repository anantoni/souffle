/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file FrozenSet.h
 *
 * Read-only membership structure for exact lookups (contains()) of a relation that no
 * longer changes. The synthesiser gives it to a relation that is the target of an exact
 * all-column existence check in a stratum that does not write that relation; by
 * stratification such a relation is final while that stratum runs. The stratum calls
 * seal() at its start; any stratum that writes the relation calls drop() at its start,
 * and so do purge() and the end of the run.
 *
 * While sealed, contains() calls are counted per operation context. Once one context has
 * made enough calls (SOUFFLE_FROZEN_CALLS, default 4096, then at least size/16), one thread
 * builds a flat hash set of all tuples (load <= 1/2), or a bitmap for a unary relation whose
 * values are dense (range <= 64 x size); the other threads keep using the B-tree until it
 * is ready. Then contains() is answered from it: about one cache miss, and the same answer
 * as the B-tree (columns compared bitwise; relations with float columns never get one).
 *
 * Switches (environment, read once):
 *   SOUFFLE_FROZEN=0          off (seal() does nothing; every lookup goes to the B-tree).
 *   SOUFFLE_FROZEN_CALLS=C    lookups in one context before a build is considered (4096).
 *   SOUFFLE_FROZEN_MAX_MB=M   largest structure built, in MB (1024); bigger ones are declined.
 *
 ***********************************************************************/

#pragma once

#include "souffle/datastructure/DupFilter.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace souffle {
namespace frozen {

inline bool on() {
    static const bool v = dup::detail::envLong("SOUFFLE_FROZEN", 1) != 0;
    return v;
}

inline std::uint64_t firstCalls() {
    static const std::uint64_t v =
            static_cast<std::uint64_t>(std::max(1L, dup::detail::envLong("SOUFFLE_FROZEN_CALLS", 4096)));
    return v;
}

inline std::size_t maxBytes() {
    static const std::size_t v =
            static_cast<std::size_t>(std::max(0L, dup::detail::envLong("SOUFFLE_FROZEN_MAX_MB", 1024)))
            << 20;
    return v;
}

inline bool statsOn() {
    static const bool v = dup::detail::envLong("SOUFFLE_FROZEN_STATS", 0) != 0;
    return v;
}

/** Per operation context: contains() calls seen while the relation is sealed. */
struct Probe {
    std::uint64_t calls = 0;
};

template <class Tuple>
class Lookup {
public:
    enum : int { CLOSED = 0, SEALED = 1, BUILDING = 2, READY = 3, DECLINED = 4 };

    Lookup() = default;
    Lookup(const Lookup&) = delete;
    Lookup& operator=(const Lookup&) = delete;

    /** The relation is final from now on (until drop()). Not concurrent with lookups. */
    void seal() {
        if (!on() || state.load(std::memory_order_relaxed) != CLOSED) {
            return;
        }
        want.store(firstCalls(), std::memory_order_relaxed);
        sized = false;
        state.store(SEALED, std::memory_order_release);
    }

    /** Bytes held by the structure (diagnosis, MemDump.h) */
    std::size_t bytes() const {
        return slots.capacity() * sizeof(Tuple) + bits.capacity() * sizeof(std::uint64_t);
    }

    /** The relation may change: forget the structure. Not concurrent with lookups. */
    void drop() {
        state.store(CLOSED, std::memory_order_relaxed);
        std::vector<Tuple>().swap(slots);
        std::vector<std::uint64_t>().swap(bits);
        mask = 0;
        hasEmpty = false;
        bitmap = false;
    }

    /**
     * Answer contains(t) for the master index ind if possible: 1 = present, 0 = absent,
     * -1 = not answered (use the B-tree).
     */
    template <class Ind>
    int lookup(const Tuple& t, const Ind& ind, Probe& p) const {
        const int s = state.load(std::memory_order_acquire);
        if (s == READY) {
            return probe(t) ? 1 : 0;
        }
        if (s == SEALED && ++p.calls >= want.load(std::memory_order_relaxed)) {
            build(ind);
        }
        return -1;
    }

private:
    static constexpr std::size_t N = std::tuple_size<Tuple>::value;

    bool probe(const Tuple& t) const {
        if constexpr (N == 1) {
            if (bitmap) {
                const std::uint64_t v = static_cast<std::uint64_t>(
                        static_cast<std::int64_t>(t[0]) - static_cast<std::int64_t>(lo));
                return v < range && ((bits[v >> 6] >> (v & 63)) & 1) != 0;
            }
        }
        if (t == empty) {
            return hasEmpty;
        }
        std::size_t i = static_cast<std::size_t>(dup::hashTuple(t)) & mask;
        while (true) {
            const Tuple& x = slots[i];
            if (x == t) {
                return true;
            }
            if (x == empty) {
                return false;
            }
            i = (i + 1) & mask;
        }
    }

    template <class Ind>
    void build(const Ind& ind) const {
        int expected = SEALED;
        if (!state.compare_exchange_strong(expected, BUILDING, std::memory_order_acq_rel)) {
            return;
        }
        std::size_t n = 0;
        std::int64_t mn = 0;
        std::int64_t mx = -1;
        for (const auto& x : ind) {
            if constexpr (N == 1) {
                const std::int64_t v = static_cast<std::int64_t>(x[0]);
                if (n == 0 || v < mn) mn = v;
                if (n == 0 || v > mx) mx = v;
            }
            n++;
        }
        if (!sized) {
            // pay for the build only when the lookups clearly outnumber the tuples
            sized = true;
            const std::uint64_t w = std::max<std::uint64_t>(firstCalls(), n / 16);
            if (w > want.load(std::memory_order_relaxed)) {
                want.store(w, std::memory_order_relaxed);
                state.store(SEALED, std::memory_order_release);
                return;
            }
        }
        bool useBitmap = false;
        std::uint64_t r = 0;
        if constexpr (N == 1) {
            r = n == 0 ? 0 : static_cast<std::uint64_t>(mx - mn) + 1;
            useBitmap = n > 0 && r <= 64 * static_cast<std::uint64_t>(n);
        }
        std::size_t cap = 2;
        while (cap < 2 * n) {
            cap <<= 1;
        }
        const std::size_t bytes = useBitmap ? ((r + 63) / 64) * 8 : cap * sizeof(Tuple);
        if (bytes > maxBytes()) {
            if (statsOn()) {
                std::fprintf(stderr, "frozen: declined %zu tuples (%zu MB)\n", n, bytes >> 20);
            }
            state.store(DECLINED, std::memory_order_release);
            return;
        }
        if (useBitmap) {
            lo = static_cast<RamDomainType>(mn);
            range = r;
            bits.assign((r + 63) / 64, 0);
            for (const auto& x : ind) {
                const std::uint64_t v =
                        static_cast<std::uint64_t>(static_cast<std::int64_t>(x[0]) - static_cast<std::int64_t>(lo));
                bits[v >> 6] |= std::uint64_t(1) << (v & 63);
            }
            bitmap = true;
        } else {
            // the empty-slot marker: all columns -1 (a tuple equal to it is kept as a flag)
            for (std::size_t k = 0; k < N; k++) {
                empty[k] = static_cast<RamDomainType>(-1);
            }
            slots.assign(cap, empty);
            mask = cap - 1;
            for (const auto& x : ind) {
                Tuple t;
                for (std::size_t k = 0; k < N; k++) {
                    t[k] = x[k];
                }
                if (t == empty) {
                    hasEmpty = true;
                    continue;
                }
                std::size_t i = static_cast<std::size_t>(dup::hashTuple(t)) & mask;
                while (!(slots[i] == empty)) {
                    i = (i + 1) & mask;
                }
                slots[i] = t;
            }
        }
        if (statsOn()) {
            std::fprintf(stderr, "frozen: built %s for %zu tuples (%zu KB)\n", useBitmap ? "bitmap" : "hash set",
                    n, bytes >> 10);
        }
        state.store(READY, std::memory_order_release);
    }

    using RamDomainType = std::remove_cv_t<std::remove_reference_t<decltype(std::declval<Tuple&>()[0])>>;

    mutable std::atomic<int> state{CLOSED};
    mutable std::atomic<std::uint64_t> want{0};
    mutable bool sized = false;
    mutable std::vector<Tuple> slots;
    mutable std::size_t mask = 0;
    mutable Tuple empty{};
    mutable bool hasEmpty = false;
    mutable bool bitmap = false;
    mutable std::vector<std::uint64_t> bits;
    mutable RamDomainType lo = 0;
    mutable std::uint64_t range = 0;
};

}  // namespace frozen
}  // namespace souffle
