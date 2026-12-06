/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026 The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file BatchSkip.h
 *
 * Run-time state of "batch skip" for compiled programs (docs/batch-skip.md).
 *
 * One Rule object per qualifying rule. An activation is one edge tuple with
 * one payload set (the payload columns of the payload atom for the edge's
 * route). Each set gets an id from an exact intern table: sets are kept in a
 * canonical (sorted) order, hashed with 128 bits, and on a hash match the
 * stored rows are compared, so equal ids mean equal sets. The target table
 * holds the (key, set id) pairs of activations that ran. An activation whose
 * pair is already there is skipped.
 *
 * Run-time switches (environment):
 *   SOUFFLE_BATCH_SKIP=off          never skip
 *   SOUFFLE_BATCH_SKIP_EXACT=0      ids from the 128-bit hash only (no stored rows, no compare)
 *   SOUFFLE_BATCH_SKIP_MIN_ACTS=n   activations before the adaptive check (default 200000)
 *   SOUFFLE_BATCH_SKIP_MIN_HIT=f    turn a rule off when its hit rate is below f (default 0.05)
 *   SOUFFLE_BATCH_SKIP_STATS=1      print per-rule counters to stderr at the end of the loop
 *
 ***********************************************************************/

#pragma once

#include "souffle/RamTypes.h"
#include "souffle/utility/ParallelUtil.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_set>
#include <string>
#include <unordered_map>
#include <vector>
#if defined(_OPENMP) && defined(__GNUC__) && !defined(__clang__)
#include <parallel/algorithm>
#define SOUFFLE_BATCH_SKIP_PSORT 1
#endif

namespace souffle::batchskip {

inline uint64_t mix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

inline uint64_t word(RamDomain v) {
    return static_cast<uint64_t>(static_cast<RamUnsigned>(v));
}

struct SetRef {
    uint64_t a = 0;
    uint64_t b = 0;
    bool operator==(const SetRef& o) const {
        return a == o.a && b == o.b;
    }
};

/** Counters kept per thread and merged after each parallel loop. */
struct LocalStats {
    uint64_t acts = 0;
    uint64_t hits = 0;
    uint64_t skippedElems = 0;
    uint64_t performedElems = 0;
    uint64_t cacheHits = 0;
};

/** Per-thread scratch: canonical rows of the current set, a route cache, and counters. */
template <std::size_t W, std::size_t R>
struct Local {
    struct RouteHash {
        std::size_t operator()(const std::array<RamDomain, R>& r) const {
            uint64_t h = 0x51ed270b27b5d7a1ULL;
            for (std::size_t i = 0; i < R; i++) {
                h = mix64(h ^ word(r[i]));
            }
            return static_cast<std::size_t>(h);
        }
    };
    struct Cached {
        SetRef ref;
        std::size_t n;
    };
    std::vector<std::array<RamDomain, W>> rows;
    std::unordered_map<std::array<RamDomain, R>, Cached, RouteHash> cache;
    LocalStats st;
};

/** Sort rows; in parallel (GNU parallel mode) when large and called outside a parallel region. */
template <class V, class Cmp>
void sortRows(V& v, Cmp cmp) {
#ifdef SOUFFLE_BATCH_SKIP_PSORT
    if (v.size() >= 20000) {
        __gnu_parallel::sort(v.begin(), v.end(), cmp);
        return;
    }
#endif
    std::sort(v.begin(), v.end(), cmp);
}

template <std::size_t K, std::size_t W>
class Rule {
public:
    Rule() = default;
    Rule(const Rule&) = delete;
    Rule& operator=(const Rule&) = delete;

    /** Called before the loop that evaluates the rule. */
    void begin(const char* ruleName) {
        clear();
        name = ruleName;
        const char* off = std::getenv("SOUFFLE_BATCH_SKIP");
        on.store(!(off != nullptr && (std::strcmp(off, "off") == 0 || std::strcmp(off, "0") == 0)));
        const char* ex = std::getenv("SOUFFLE_BATCH_SKIP_EXACT");
        exact = !(ex != nullptr && std::strcmp(ex, "0") == 0);
        const char* ma = std::getenv("SOUFFLE_BATCH_SKIP_MIN_ACTS");
        minActs = ma != nullptr ? std::strtoull(ma, nullptr, 10) : 200000;
        const char* mh = std::getenv("SOUFFLE_BATCH_SKIP_MIN_HIT");
        minHit = mh != nullptr ? std::strtod(mh, nullptr) : 0.05;
        const char* ps = std::getenv("SOUFFLE_BATCH_SKIP_STATS");
        printStats = ps != nullptr && std::strcmp(ps, "0") != 0;
        decided = false;
    }

    bool active() const {
        return on.load(std::memory_order_relaxed);
    }

    /** Id of the set in rows (rows are reordered into canonical order). */
    SetRef intern(std::vector<std::array<RamDomain, W>>& rows) {
        if (!std::is_sorted(rows.begin(), rows.end())) {
            std::sort(rows.begin(), rows.end());
        }
        uint64_t a = 0x243f6a8885a308d3ULL ^ rows.size();
        uint64_t b = 0x13198a2e03707344ULL + rows.size() * 0x9e3779b97f4a7c15ULL;
        for (const auto& r : rows) {
            for (std::size_t i = 0; i < W; i++) {
                const uint64_t v = word(r[i]);
                a = mix64(a ^ v);
                b = mix64(b + (v ^ 0xa4093822299f31d0ULL));
            }
        }
        if (!exact) {
            return SetRef{a, b};
        }
        Shard& sh = sets[a >> (64 - SHARD_BITS)];
        std::lock_guard<std::mutex> lock(sh.m);
        sh.lookups++;
        auto range = sh.byHash.equal_range(a);
        for (auto it = range.first; it != range.second; ++it) {
            const Rec& rec = sh.recs[it->second];
            if (rec.b == b && rec.n == rows.size()) {
                if (std::equal(rows.begin(), rows.end(), sh.rows.begin() + static_cast<std::ptrdiff_t>(rec.off))) {
                    sh.found++;
                    return SetRef{(static_cast<uint64_t>(&sh - sets) << 40) | it->second, 0};
                }
                sh.collisions++;
            }
        }
        const uint64_t idx = sh.recs.size();
        sh.recs.push_back(Rec{b, sh.rows.size(), rows.size()});
        sh.rows.insert(sh.rows.end(), rows.begin(), rows.end());
        sh.byHash.emplace(a, idx);
        return SetRef{(static_cast<uint64_t>(&sh - sets) << 40) | idx, 0};
    }

    /** Record an activation: true when it must run (first time for this key and set), false to skip. */
    template <std::size_t R>
    bool claim(Local<W, R>& loc, const std::array<RamDomain, K>& key, const SetRef& s, std::size_t n) {
        loc.st.acts++;
        Key k{key, s};
        const std::size_t h = KeyHash{}(k);
        TShard& sh = table[h >> (sizeof(std::size_t) * 8 - SHARD_BITS)];
        bool inserted;
        {
            std::lock_guard<std::mutex> lock(sh.m);
            inserted = sh.keys.insert(k).second;
        }
        if (inserted) {
            loc.st.performedElems += n;
        } else {
            loc.st.hits++;
            loc.st.skippedElems += n;
        }
        return inserted;
    }

    template <std::size_t R>
    void merge(const Local<W, R>& loc) {
        std::lock_guard<std::mutex> lock(statsLock);
        st.acts += loc.st.acts;
        st.hits += loc.st.hits;
        st.skippedElems += loc.st.skippedElems;
        st.performedElems += loc.st.performedElems;
        st.cacheHits += loc.st.cacheHits;
    }

    /** After each run of a skipping query (serial): adaptive off-switch. */
    void endQuery() {
        queries++;
        if (decided || st.acts < minActs) {
            return;
        }
        decided = true;
        if (static_cast<double>(st.hits) < minHit * static_cast<double>(st.acts)) {
            disabledAt = st.acts;
            report("off (low hit rate)");
            on.store(false);
            freeTables();
        }
    }

    /** After the loop. */
    void finish() {
        report("end");
        clear();
    }

private:
    static constexpr std::size_t SHARD_BITS = 6;
    static constexpr std::size_t SHARDS = std::size_t(1) << SHARD_BITS;

    struct Rec {
        uint64_t b;
        std::size_t off;
        std::size_t n;
    };
    struct Shard {
        std::mutex m;
        std::unordered_multimap<uint64_t, uint64_t> byHash;
        std::vector<Rec> recs;
        std::vector<std::array<RamDomain, W>> rows;
        uint64_t lookups = 0;
        uint64_t found = 0;
        uint64_t collisions = 0;
    };
    struct Key {
        std::array<RamDomain, K> k;
        SetRef s;
        bool operator==(const Key& o) const {
            return k == o.k && s == o.s;
        }
    };
    struct KeyHash {
        std::size_t operator()(const Key& x) const {
            uint64_t h = mix64(x.s.a ^ mix64(x.s.b));
            for (std::size_t i = 0; i < K; i++) {
                h = mix64(h ^ word(x.k[i]));
            }
            return static_cast<std::size_t>(h);
        }
    };
    struct TShard {
        std::mutex m;
        std::unordered_set<Key, KeyHash> keys;
    };

    void freeTables() {
        for (auto& sh : sets) {
            std::unordered_multimap<uint64_t, uint64_t>().swap(sh.byHash);
            std::vector<Rec>().swap(sh.recs);
            std::vector<std::array<RamDomain, W>>().swap(sh.rows);
        }
        for (auto& sh : table) {
            std::unordered_set<Key, KeyHash>().swap(sh.keys);
        }
    }

    void clear() {
        freeTables();
        for (auto& sh : sets) {
            sh.lookups = sh.found = sh.collisions = 0;
        }
        st = LocalStats{};
        queries = 0;
        disabledAt = 0;
        decided = false;
    }

    void report(const char* when) {
        if (!printStats) {
            return;
        }
        uint64_t lookups = 0, found = 0, collisions = 0, nsets = 0, nrows = 0, nkeys = 0;
        for (auto& sh : sets) {
            lookups += sh.lookups;
            found += sh.found;
            collisions += sh.collisions;
            nsets += sh.recs.size();
            nrows += sh.rows.size();
        }
        for (auto& sh : table) {
            nkeys += sh.keys.size();
        }
        const uint64_t elems = st.skippedElems + st.performedElems;
        std::fprintf(stderr,
                "batch-skip [%s] %s\n  acts=%llu hits=%llu (%.1f%%) elems=%llu skipped=%llu (%.1f%%) "
                "cache_hits=%llu queries=%llu exact=%d\n  sets: lookups=%llu found=%llu collisions=%llu "
                "stored=%llu rows=%llu (%.1f MB) keys=%llu\n",
                when, name.c_str(), (unsigned long long)st.acts, (unsigned long long)st.hits,
                st.acts ? 100.0 * st.hits / st.acts : 0.0, (unsigned long long)elems,
                (unsigned long long)st.skippedElems, elems ? 100.0 * st.skippedElems / elems : 0.0,
                (unsigned long long)st.cacheHits, (unsigned long long)queries, exact ? 1 : 0,
                (unsigned long long)lookups, (unsigned long long)found, (unsigned long long)collisions,
                (unsigned long long)nsets, (unsigned long long)nrows,
                nrows * sizeof(std::array<RamDomain, W>) / 1e6, (unsigned long long)nkeys);
    }

    Shard sets[SHARDS];
    TShard table[SHARDS];
    std::mutex statsLock;
    LocalStats st;
    std::string name;
    std::atomic<bool> on{true};
    bool exact = true;
    bool decided = false;
    bool printStats = false;
    uint64_t minActs = 200000;
    double minHit = 0.05;
    uint64_t queries = 0;
    uint64_t disabledAt = 0;
};

}  // namespace souffle::batchskip
