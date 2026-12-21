/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file SetLayout.h
 *
 * "Set layout" relation: R(k1..kn, p1..pm) stored as keys -> set of elements.
 * See docs/set-layout.md.
 *
 *  - ELEMENTS: every distinct payload tuple (p1..pm) gets a dense element id.
 *  - KEYS:     every distinct key tuple gets a dense slot. A slot holds either a
 *              young set (a sorted vector of element ids, still changing) or the
 *              id of an old, frozen, shared set.
 *  - SETS:     frozen sets, deduplicated by content (hash-consing); each has a
 *              fingerprint, the wrapping sum of mix(e) over its elements, which is
 *              order-independent and maintained incrementally for young sets.
 *  - REVERSE:  element -> frozen sets containing it -> keys holding the set, and
 *              element -> young keys containing it. Built only when a search binds
 *              payload columns without binding all key columns.
 *
 * A generational pass (gc) runs at the end of every mergeFrom() (the merge of
 * @new into the full relation, i.e. the round boundary of semi-naive evaluation,
 * where no other thread touches the relation). It freezes keys that did not
 * change for `age` rounds, interning their sets.
 *
 * Thread safety: reads (contains, ranges, iteration) are lock-free and may run
 * concurrently with each other. insert() takes a mutex. Reads must not run
 * concurrently with writes; Soufflé's statement structure guarantees that.
 *
 ***********************************************************************/

#pragma once

#include "souffle/utility/RoundTeam.h"

#include "souffle/RamTypes.h"
#include "souffle/utility/ContainerUtil.h"
#ifdef _OPENMP
#include <omp.h>
#endif
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <type_traits>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace souffle {
namespace setlayout {

inline uint64_t mix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

inline uint64_t hashValues(const RamDomain* v, std::size_t n) {
    uint64_t h = 0x84222325cbf29ce4ULL ^ n;
    for (std::size_t i = 0; i < n; i++) {
        h = mix64(h ^ static_cast<uint32_t>(v[i]));
    }
    return h;
}

/** Contribution of one element to a set fingerprint. */
inline uint64_t elemFingerprint(uint32_t e) {
    return mix64(0x5bd1e9955bd1e995ULL ^ e);
}

/**
 * Open-addressing hash table of 32-bit ids. The values behind an id live with the
 * owner; lookups pass the hash and an equality test on ids.
 */
class IdTable {
public:
    static constexpr uint32_t NONE = 0xFFFFFFFFu;

    template <typename Eq>
    uint32_t find(uint64_t h, Eq&& eq) const {
        if (ids.empty()) return NONE;
        const uint32_t tag = static_cast<uint32_t>(h >> 32);
        std::size_t i = h & mask;
        while (true) {
            uint32_t id = ids[i];
            if (id == NONE) return NONE;
            if (tags[i] == tag && eq(id)) return id;
            i = (i + 1) & mask;
        }
    }

    /** Insert an id that is not present. hashOf(id) recomputes hashes when growing. */
    template <typename HashOf>
    void insert(uint64_t h, uint32_t id, HashOf&& hashOf) {
        if ((count + 1) * 10 > ids.size() * 7) {
            grow(hashOf);
        }
        place(h, id);
        count++;
    }

    /**
     * Insert many ids that are not present, with T threads: grows once (old ids re-placed in
     * parallel), then places the new (hash, id) pairs of every shard in parallel (slots claimed
     * by compare-and-swap). No find() may run concurrently.
     */
    template <typename HashOf>
    void bulkInsert(const std::vector<std::vector<std::pair<uint64_t, uint32_t>>>& shards, HashOf&& hashOf,
            std::size_t T) {
        std::size_t add = 0;
        for (const auto& v : shards) add += v.size();
        if (add == 0) return;
        std::size_t cap = ids.empty() ? 64 : ids.size();
        while ((count + add) * 10 > cap * 7) cap *= 2;
        const int nt = static_cast<int>(std::max<std::size_t>(1, T));
        if (cap != ids.size()) {
            std::vector<uint32_t> old;
            old.swap(ids);
            ids.assign(cap, NONE);
            tags.assign(cap, 0);
            mask = cap - 1;
            const std::size_t m = old.size();
#pragma omp parallel for schedule(static, 65536) num_threads(nt)
            for (std::size_t i = 0; i < m; i++) {
                if (old[i] != NONE) placeAtomic(hashOf(old[i]), old[i]);
            }
        }
        const std::size_t S = shards.size();
#pragma omp parallel for schedule(dynamic, 1) num_threads(nt)
        for (std::size_t sh = 0; sh < S; sh++) {
            for (const auto& [h, id] : shards[sh]) placeAtomic(h, id);
        }
        count += add;
    }

    void clear() {
        ids.clear();
        tags.clear();
        count = 0;
        mask = 0;
    }

    std::size_t size() const {
        return count;
    }

    std::size_t memoryBytes() const {
        return ids.capacity() * 4 + tags.capacity() * 4;
    }

private:
    void placeAtomic(uint64_t h, uint32_t id) {
        std::size_t i = h & mask;
        while (true) {
            uint32_t expected = NONE;
            if (ids[i] == NONE && __atomic_compare_exchange_n(&ids[i], &expected, id, false, __ATOMIC_RELAXED,
                                          __ATOMIC_RELAXED)) {
                tags[i] = static_cast<uint32_t>(h >> 32);
                return;
            }
            i = (i + 1) & mask;
        }
    }

    void place(uint64_t h, uint32_t id) {
        std::size_t i = h & mask;
        while (ids[i] != NONE) {
            i = (i + 1) & mask;
        }
        ids[i] = id;
        tags[i] = static_cast<uint32_t>(h >> 32);
    }

    template <typename HashOf>
    void grow(HashOf&& hashOf) {
        std::size_t cap = ids.empty() ? 64 : ids.size() * 2;
        std::vector<uint32_t> old;
        old.swap(ids);
        tags.assign(cap, 0);
        ids.assign(cap, NONE);
        mask = cap - 1;
        for (uint32_t id : old) {
            if (id != NONE) place(hashOf(id), id);
        }
    }

    std::vector<uint32_t> ids;
    std::vector<uint32_t> tags;
    std::size_t count = 0;
    std::size_t mask = 0;
};

/**
 * Flat store of fixed-width value rows (key tuples or payload tuples) with a hash
 * index from row contents to row id, plus optional projection indexes: for a subset
 * of the columns, row groups with equal projected values.
 */
class RowStore {
public:
    explicit RowStore(std::size_t width) : width(width) {}

    std::size_t rows() const {
        return n;
    }

    const RamDomain* row(uint32_t id) const {
        return &vals[static_cast<std::size_t>(id) * width];
    }

    uint32_t find(const RamDomain* v) const {
        const uint64_t h = hashValues(v, width);
        return table.find(h, [&](uint32_t id) { return std::memcmp(row(id), v, width * sizeof(RamDomain)) == 0; });
    }

    /** Returns (id, created). */
    std::pair<uint32_t, bool> findOrAdd(const RamDomain* v) {
        const uint64_t h = hashValues(v, width);
        uint32_t id = table.find(
                h, [&](uint32_t i) { return std::memcmp(row(i), v, width * sizeof(RamDomain)) == 0; });
        if (id != IdTable::NONE) return {id, false};
        id = static_cast<uint32_t>(n++);
        vals.insert(vals.end(), v, v + width);
        table.insert(h, id, [&](uint32_t i) { return hashValues(row(i), width); });
        for (auto& p : projections) {
            p.add(*this, id);
        }
        return {id, true};
    }

    /**
     * Add the rows rowOf(0..m) that are not present (duplicates among them allowed), with T threads.
     * New rows get ids n, n+1, ... in an order that depends only on the rows (shard by hash, then
     * hash and contents), not on T. Projection indexes are updated serially.
     */
    template <typename RowOf>
    void bulkAdd(std::size_t m, RowOf&& rowOf, std::size_t T) {
        if (m == 0) return;
        T = std::max<std::size_t>(1, T);
        const int nt = static_cast<int>(T);
        constexpr unsigned SB = 10;
        constexpr std::size_t S = std::size_t(1) << SB;
        std::vector<uint64_t> hs(m);
        // per thread chunk, per shard: candidate indices
        std::vector<std::vector<std::vector<uint32_t>>> byShard(T, std::vector<std::vector<uint32_t>>(S));
#pragma omp parallel for schedule(static, 1) num_threads(nt)
        for (std::size_t t = 0; t < T; t++) {
            const std::size_t b = m * t / T, e = m * (t + 1) / T;
            auto& mine = byShard[t];
            for (std::size_t i = b; i < e; i++) {
                hs[i] = hashValues(rowOf(i), width);
                mine[hs[i] >> (64 - SB)].push_back(static_cast<uint32_t>(i));
            }
        }
        // per shard: distinct rows not yet present, sorted by (hash, contents)
        std::vector<std::vector<uint32_t>> fresh(S);
        auto less = [&](std::size_t a, std::size_t b) {
            if (hs[a] != hs[b]) return hs[a] < hs[b];
            return std::memcmp(rowOf(a), rowOf(b), width * sizeof(RamDomain)) < 0;
        };
        auto same = [&](std::size_t a, std::size_t b) {
            return hs[a] == hs[b] && std::memcmp(rowOf(a), rowOf(b), width * sizeof(RamDomain)) == 0;
        };
#pragma omp parallel for schedule(dynamic, 1) num_threads(nt)
        for (std::size_t sh = 0; sh < S; sh++) {
            std::vector<uint32_t> c;
            std::size_t k = 0;
            for (std::size_t t = 0; t < T; t++) k += byShard[t][sh].size();
            c.reserve(k);
            for (std::size_t t = 0; t < T; t++) {
                c.insert(c.end(), byShard[t][sh].begin(), byShard[t][sh].end());
                std::vector<uint32_t>().swap(byShard[t][sh]);
            }
            std::sort(c.begin(), c.end(), less);
            c.erase(std::unique(c.begin(), c.end(), same), c.end());
            auto& out = fresh[sh];
            for (uint32_t i : c) {
                const RamDomain* v = rowOf(i);
                if (table.find(hs[i], [&](uint32_t id) {
                        return std::memcmp(row(id), v, width * sizeof(RamDomain)) == 0;
                    }) == IdTable::NONE) {
                    out.push_back(i);
                }
            }
        }
        std::vector<std::size_t> base(S + 1, 0);
        for (std::size_t sh = 0; sh < S; sh++) base[sh + 1] = base[sh] + fresh[sh].size();
        const std::size_t total = base[S];
        if (total == 0) return;
        const std::size_t n0 = n;
        vals.resize((n0 + total) * width);
        std::vector<std::vector<std::pair<uint64_t, uint32_t>>> entries(S);
#pragma omp parallel for schedule(dynamic, 1) num_threads(nt)
        for (std::size_t sh = 0; sh < S; sh++) {
            auto& en = entries[sh];
            en.reserve(fresh[sh].size());
            for (std::size_t j = 0; j < fresh[sh].size(); j++) {
                const std::size_t i = fresh[sh][j];
                const auto id = static_cast<uint32_t>(n0 + base[sh] + j);
                std::memcpy(&vals[static_cast<std::size_t>(id) * width], rowOf(i), width * sizeof(RamDomain));
                en.emplace_back(hs[i], id);
            }
        }
        n = n0 + total;
        table.bulkInsert(entries, [&](uint32_t i) { return hashValues(row(i), width); }, T);
        for (auto& p : projections) {
            for (std::size_t id = n0; id < n; id++) p.add(*this, static_cast<uint32_t>(id));
        }
    }

    /** Add a projection index on the given columns (0-based within the row); returns its number. */
    std::size_t addProjection(const std::vector<std::size_t>& cols) {
        for (std::size_t i = 0; i < projections.size(); i++) {
            if (projections[i].cols == cols) return i;
        }
        projections.emplace_back();
        projections.back().cols = cols;
        for (uint32_t id = 0; id < n; id++) {
            projections.back().add(*this, id);
        }
        return projections.size() - 1;
    }

    /** Rows whose projected columns equal v[cols[i]] (v is a full row); nullptr if none. */
    const std::vector<uint32_t>* lookupProjection(std::size_t p, const RamDomain* v) const {
        return projections[p].lookup(*this, v);
    }

    void clear() {
        vals.clear();
        vals.shrink_to_fit();
        table.clear();
        n = 0;
        for (auto& p : projections) {
            p.table.clear();
            p.groups.clear();
            p.groups.shrink_to_fit();
        }
    }

    std::size_t memoryBytes() const {
        std::size_t b = vals.capacity() * sizeof(RamDomain) + table.memoryBytes();
        for (auto& p : projections) {
            b += p.table.memoryBytes() + p.groups.capacity() * sizeof(std::vector<uint32_t>);
            for (auto& g : p.groups) b += g.capacity() * 4;
        }
        return b;
    }

private:
    struct Projection {
        std::vector<std::size_t> cols;
        IdTable table;  // group id, hashed on the projected values of its first row
        std::vector<std::vector<uint32_t>> groups;

        uint64_t hashOf(const RamDomain* r) const {
            uint64_t h = 0x9ae16a3b2f90404fULL;
            for (auto c : cols) h = mix64(h ^ static_cast<uint32_t>(r[c]));
            return h;
        }
        bool same(const RamDomain* a, const RamDomain* b) const {
            for (auto c : cols) {
                if (a[c] != b[c]) return false;
            }
            return true;
        }
        void add(const RowStore& s, uint32_t id) {
            const RamDomain* r = s.row(id);
            const uint64_t h = hashOf(r);
            uint32_t g = table.find(h, [&](uint32_t gi) { return same(s.row(groups[gi][0]), r); });
            if (g == IdTable::NONE) {
                g = static_cast<uint32_t>(groups.size());
                groups.emplace_back();
                table.insert(h, g, [&](uint32_t gi) { return hashOf(s.row(groups[gi][0])); });
            }
            groups[g].push_back(id);
        }
        const std::vector<uint32_t>* lookup(const RowStore& s, const RamDomain* v) const {
            const uint64_t h = hashOf(v);
            uint32_t g = table.find(h, [&](uint32_t gi) { return same(s.row(groups[gi][0]), v); });
            return g == IdTable::NONE ? nullptr : &groups[g];
        }
    };

    std::size_t width;
    std::size_t n = 0;
    std::vector<RamDomain> vals;
    IdTable table;
    std::vector<Projection> projections;
};

/** Counters of one relation, cumulative unless noted. */
struct Stats {
    std::size_t rounds = 0;
    std::size_t promotions = 0;  // young -> old
    std::size_t demotions = 0;   // old -> young ("promotions back")
    std::size_t internHits = 0;  // promotions that reused an existing set
    std::size_t setsCreated = 0;
    std::size_t setsFreed = 0;
};

}  // namespace setlayout

/**
 * The set-layout relation. Arity columns; keyCols are the key columns (in key order),
 * the rest, in column order, are the payload.
 */
template <std::size_t Arity>
class SetLayoutRelation {
public:
    using t_tuple = Tuple<RamDomain, Arity>;
    using RowStore = setlayout::RowStore;
    using IdTable = setlayout::IdTable;
    static constexpr uint32_t NONE = IdTable::NONE;
    static constexpr uint32_t YOUNG = 0xFFFFFFFEu;  // keyState of a young key

    /**
     * When a young key is frozen. Fixed: after `age` merges without change. Sticky: like Fixed,
     * but a key that was demoted once stays young. Double: the age doubles with every demotion
     * of the key.
     */
    enum class Policy { Fixed, Sticky, Double };

    /** One search the relation must answer: the columns bound by equality. */
    enum class Route { Scan, Key, PayloadExact, PayloadProj, KeyProj };

    SetLayoutRelation(std::string name, const std::vector<std::size_t>& keyColumns,
            const std::vector<std::string>& searches)
            : name(std::move(name)), keyCols(keyColumns), keys(keyColumns.size()),
              elems(Arity - keyColumns.size()) {
        assert(!keyCols.empty() && keyCols.size() < Arity);
        std::vector<bool> isKey(Arity, false);
        for (auto c : keyCols) isKey[c] = true;
        for (std::size_t c = 0; c < Arity; c++) {
            if (!isKey[c]) payCols.push_back(c);
        }
        for (const auto& s : searches) {
            routes.push_back(makeRoute(s));
        }
        if (const char* a = std::getenv("SOUFFLE_SETLAYOUT_AGE")) age = std::strtoul(a, nullptr, 10);
        if (const char* g = std::getenv("SOUFFLE_SETLAYOUT_GC")) gcOn = std::string(g) != "off";
        timesOn = std::getenv("SOUFFLE_SETLAYOUT_TIMES") != nullptr;
        if (const char* v = std::getenv("SOUFFLE_SETLAYOUT_VERDICT")) verdictPath = v;
        if (const char* r = std::getenv("SOUFFLE_SETLAYOUT_SAMPLE_ROUND")) sampleRound = std::strtoul(r, nullptr, 10);
        if (const char* m = std::getenv("SOUFFLE_SETLAYOUT_MIN_RATIO")) minRatio = std::strtod(m, nullptr);
        if (const char* d = std::getenv("SOUFFLE_SETLAYOUT_STALE_DIV")) staleDiv = std::max(1ul, std::strtoul(d, nullptr, 10));
        if (const char* m = std::getenv("SOUFFLE_SETLAYOUT_PAR_MIN")) parMin = std::strtoul(m, nullptr, 10);
        if (const char* m = std::getenv("SOUFFLE_SETLAYOUT_ROUND_MIN")) roundMin = std::strtod(m, nullptr);
        if (const char* m = std::getenv("SOUFFLE_SETLAYOUT_MISS_CAP")) missCap = std::max(1ul, std::strtoul(m, nullptr, 10));
        if (const char* m = std::getenv("SOUFFLE_SETLAYOUT_BULK_MIN")) {
            bulkNewMin = std::strtoul(m, nullptr, 10);
            if (bulkNewMin == 0) bulkNewMin = ~std::size_t(0);
        }
        if (const char* p = std::getenv("SOUFFLE_SETLAYOUT_POLICY")) {
            std::string ps(p);
            policy = ps == "sticky" ? Policy::Sticky : ps == "double" ? Policy::Double : Policy::Fixed;
        }
        if (const char* l = std::getenv("SOUFFLE_SETLAYOUT_LOG")) {
            logOn = std::string(l) == "all" || std::string(l).find(this->name) != std::string::npos ||
                    std::string(l) == "1";
        }
    }

    ~SetLayoutRelation() {
        if (!verdictPath.empty() && !finalWritten) writeVerdict("final");
        if (timesOn) {
            std::fprintf(stderr,
                    "setlayout-times %s merges %zu lookup %.3f number %.3f merge %.3f book %.3f revadd %.3f "
                    "gc-promote %.3f gc-prune %.3f gc-free %.3f total %.3f\n",
                    name.c_str(), stats.rounds, times[0], times[1], times[2], times[3], times[4], times[5],
                    times[6], times[7], times[0] + times[1] + times[2] + times[3] + times[4] + times[5] + times[6] + times[7]);
        }
    }

    SetLayoutRelation(const SetLayoutRelation&) = delete;
    SetLayoutRelation& operator=(const SetLayoutRelation&) = delete;

    // ------------------------------------------------------------------ ranges

    /** A key's elements: one sorted run, or two disjoint sorted runs (a young key on a frozen base). */
    struct Entry {
        uint32_t slot;
        const uint32_t* b;
        const uint32_t* e;
        const uint32_t* b2 = nullptr;
        const uint32_t* e2 = nullptr;
    };

    /**
     * How a range enumerates its keys: a slot interval (scans), a list of slots (part of the
     * key bound), one entry (the whole key bound), or the holders of elements via the reverse
     * index (payload bound). No mode allocates: lists point into the relation.
     */
    enum class Mode { Interval, SlotList, Single, Holders };

    class Range;

    class iterator {
    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = t_tuple;
        using difference_type = std::ptrdiff_t;
        using pointer = const t_tuple*;
        using reference = const t_tuple&;

        iterator() = default;

        const t_tuple& operator*() const {
            return value;
        }
        const t_tuple* operator->() const {
            return &value;
        }
        iterator& operator++() {
            ++cur;
            settle();
            return *this;
        }
        bool operator==(const iterator& o) const {
            if (atEnd || o.atEnd) return atEnd == o.atEnd;
            return i == o.i && ui == o.ui && pi == o.pi && cur == o.cur;
        }
        bool operator!=(const iterator& o) const {
            return !(*this == o);
        }

    private:
        friend class Range;
        friend class SetLayoutRelation;

        const SetLayoutRelation* rel = nullptr;
        Mode mode = Mode::Interval;
        // position: Interval: slot i; SlotList: list[i]; Single: i == 0;
        // Holders: element list[i] (or list[0] when unitsOuter), unit ui, slot pi in the unit
        std::size_t i = 0;
        std::size_t to = 0;  // end of the outer index (i, or ui when unitsOuter)
        std::size_t ui = 0;
        std::size_t pi = 0;
        const uint32_t* list = nullptr;
        bool unitsOuter = false;
        Entry one{0, nullptr, nullptr};
        uint32_t probe = NONE;  // SlotList with all payload columns bound: the one element to find per key
        bool atEnd = true;
        uint32_t slot = 0;
        const uint32_t* cur = nullptr;
        const uint32_t* end = nullptr;
        const uint32_t* cur2 = nullptr;  // second run of the key (young key on a frozen base)
        const uint32_t* end2 = nullptr;
        t_tuple bound{};       // filter values (equality columns of mask)
        uint64_t keyMask = 0;  // bit j: key column j must equal bound
        uint64_t payMask = 0;  // bit j: payload column j must equal bound
        t_tuple value{};

        uint32_t holderElem() const {
            return unitsOuter ? list[0] : list[static_cast<std::size_t>(i)];
        }

        /**
         * Holders: move (i, ui, pi) to the next existing candidate. Units of element e are its
         * frozen sets revOld[e][0..n) followed by its young keys (unit n). False at the end.
         */
        bool holdersNormalize() {
            while (true) {
                if (unitsOuter) {
                    if (ui >= to) return false;
                } else if (i >= to) {
                    return false;
                }
                const uint32_t e = holderElem();
                const auto& ro = rel->revOld[e];
                if (ui < ro.size()) {
                    const FrozenSet& st = rel->sets[ro[ui]];
                    if (st.refs > 0 && pi < st.keys.size()) return true;
                } else if (ui == ro.size()) {
                    if (pi < rel->revYoung[e].size()) return true;
                } else if (!unitsOuter) {
                    ++i;
                    ui = 0;
                    pi = 0;
                    continue;
                }
                ++ui;
                pi = 0;
            }
        }

        bool positionValid() {
            if (mode == Mode::Holders) return holdersNormalize();
            return i < to;
        }

        void step() {
            if (mode == Mode::Holders) {
                ++pi;
            } else {
                ++i;
            }
        }

        /** Load the entry at the current (valid) position; false if it fails the key filter. */
        bool load() {
            cur2 = end2 = nullptr;
            switch (mode) {
                case Mode::Interval:
                    slot = static_cast<uint32_t>(i);
                    rel->span2(slot, cur, end, cur2, end2);
                    break;
                case Mode::SlotList:
                    slot = list[i];
                    rel->span2(slot, cur, end, cur2, end2);
                    if (probe != NONE) {
                        // binary search the element instead of filtering the whole set
                        const uint32_t* p = std::lower_bound(cur, end, probe);
                        if (p != end && *p == probe) {
                            cur = p;
                            end = p + 1;
                            cur2 = end2 = nullptr;
                        } else {
                            p = std::lower_bound(cur2, end2, probe);
                            if (p == end2 || *p != probe) return false;
                            cur = p;
                            end = p + 1;
                            cur2 = end2 = nullptr;
                        }
                    }
                    break;
                case Mode::Single:
                    slot = one.slot;
                    cur = one.b;
                    end = one.e;
                    cur2 = one.b2;
                    end2 = one.e2;
                    break;
                case Mode::Holders: {
                    const uint32_t e = holderElem();
                    const auto& ro = rel->revOld[e];
                    if (ui < ro.size()) {
                        const uint32_t sid = ro[ui];
                        slot = rel->sets[sid].keys[pi];
                        if (!rel->holdsBase(slot, sid)) return false;  // stale: the key left the set
                    } else {
                        const YRef y = rel->revYoung[e][pi];
                        if (rel->keyState[y.s] != YOUNG || rel->youngGen[y.s] != y.gen) return false;  // stale
                        slot = y.s;
                    }
                    cur = &rel->elemIds[e];
                    end = cur + 1;
                    break;
                }
            }
            const RamDomain* k = rel->keys.row(slot);
            if (keyMask != 0) {
                for (std::size_t j = 0; j < rel->keyCols.size(); j++) {
                    if (((keyMask >> j) & 1) && k[j] != bound[rel->keyCols[j]]) return false;
                }
            }
            for (std::size_t j = 0; j < rel->keyCols.size(); j++) {
                value[rel->keyCols[j]] = k[j];
            }
            return true;
        }

        bool elemMatches(uint32_t e) {
            const RamDomain* p = rel->elems.row(e);
            if (payMask != 0) {
                for (std::size_t j = 0; j < rel->payCols.size(); j++) {
                    if (((payMask >> j) & 1) && p[j] != bound[rel->payCols[j]]) return false;
                }
            }
            for (std::size_t j = 0; j < rel->payCols.size(); j++) {
                value[rel->payCols[j]] = p[j];
            }
            return true;
        }

        /** From the current position on, load the first entry that passes the key filter. */
        void findEntry() {
            while (positionValid()) {
                if (load()) return;
                step();
            }
            atEnd = true;
            cur = end = nullptr;
            cur2 = end2 = nullptr;
        }

        /** Move to the first matching tuple at or after the current element. */
        void settle() {
            while (true) {
                while (cur != end) {
                    if (elemMatches(*cur)) return;
                    ++cur;
                }
                if (cur2 != end2) {
                    cur = cur2;
                    end = end2;
                    cur2 = end2 = nullptr;
                    continue;
                }
                step();
                findEntry();
                if (atEnd) return;
            }
        }

        void first() {
            atEnd = false;
            findEntry();
            if (!atEnd) settle();
        }
    };

    class Range {
    public:
        iterator begin() const {
            iterator it = proto();
            if (mode == Mode::Holders && unitsOuter) {
                it.ui = from;
            } else {
                it.i = from;
            }
            it.first();
            return it;
        }
        iterator end() const {
            return proto();  // atEnd
        }
        bool empty() const {
            return begin().atEnd;
        }
        std::vector<Range> partition(std::size_t parts = 0) const {
            if (parts == 0) parts = 400;
            std::vector<Range> res;
            std::size_t n = to - from;
            if (n == 0) return res;
            std::size_t step = std::max<std::size_t>(1, (n + parts - 1) / parts);
            for (std::size_t a = from; a < to; a += step) {
                Range r = *this;
                r.from = a;
                r.to = std::min(to, a + step);
                res.push_back(r);
            }
            return res;
        }

    private:
        friend class SetLayoutRelation;
        const SetLayoutRelation* rel = nullptr;
        Mode mode = Mode::Interval;
        const uint32_t* list = nullptr;
        bool unitsOuter = false;
        Entry one{0, nullptr, nullptr};
        uint32_t probe = NONE;
        t_tuple bound{};
        uint64_t keyMask = 0;
        uint64_t payMask = 0;
        std::size_t from = 0;
        std::size_t to = 0;

        iterator proto() const {
            iterator it;
            it.rel = rel;
            it.mode = mode;
            it.list = list;
            it.unitsOuter = unitsOuter;
            it.one = one;
            it.probe = probe;
            it.to = to;
            it.bound = bound;
            it.keyMask = keyMask;
            it.payMask = payMask;
            return it;
        }
    };

    // ------------------------------------------------------------------ reads

    std::size_t size() const {
        return numTuples;
    }

    bool empty() const {
        return numTuples == 0;
    }

    bool contains(const t_tuple& t) const {
        RamDomain kv[Arity];
        RamDomain pv[Arity];
        splitTuple(t, kv, pv);
        uint32_t s = keys.find(kv);
        if (s == NONE) return false;
        uint32_t e = elems.find(pv);
        if (e == NONE) return false;
        return slotHas(s, e);
    }

    /** All tuples. */
    Range scan() const {
        Range r;
        r.rel = this;
        r.from = 0;
        r.to = keys.rows();
        return r;
    }

    /** Tuples matching `lower` on the equality columns of search number `routeNo`. No allocation. */
    Range range(std::size_t routeNo, const t_tuple& lower) const {
        const RouteInfo& ri = routes[routeNo];
        Range r;
        r.rel = this;
        r.bound = lower;
        RamDomain kv[Arity];
        RamDomain pv[Arity];
        splitTuple(lower, kv, pv);
        switch (ri.route) {
            case Route::Scan:
                r.from = 0;
                r.to = keys.rows();
                return r;
            case Route::Key: {
                r.mode = Mode::Single;
                r.payMask = ri.payMask;
                uint32_t s = keys.find(kv);
                if (s != NONE) {
                    Entry en{s, nullptr, nullptr};
                    span2(s, en.b, en.e, en.b2, en.e2);
                    if (ri.allPayload) {
                        // exact tuple: binary search the element (in both runs)
                        uint32_t e = elems.find(pv);
                        if (e != NONE) {
                            const uint32_t* p = std::lower_bound(en.b, en.e, e);
                            if (p != en.e && *p == e) {
                                r.one = Entry{s, p, p + 1};
                                r.to = 1;
                            } else if (en.b2 != en.e2) {
                                p = std::lower_bound(en.b2, en.e2, e);
                                if (p != en.e2 && *p == e) {
                                    r.one = Entry{s, p, p + 1};
                                    r.to = 1;
                                }
                            }
                        }
                    } else {
                        r.one = en;
                        r.to = 1;
                    }
                }
                return r;
            }
            case Route::KeyProj: {
                r.mode = Mode::SlotList;
                r.keyMask = ri.keyMask;
                r.payMask = ri.payMask;
                if (const auto* g = keys.lookupProjection(ri.proj, kv)) {
                    r.list = g->data();
                    r.to = g->size();
                }
                return r;
            }
            case Route::PayloadExact: {
                r.mode = Mode::Holders;
                r.keyMask = ri.keyMask;
                uint32_t e = elems.find(pv);
                if (e != NONE && ri.keyAlt) {
                    // two ways: the holders of e filtered by the bound key columns, or the keys
                    // with those key columns, each probed for e; take the shorter list
                    const auto* g = keys.lookupProjection(ri.proj, kv);
                    if (g == nullptr) return r;  // empty
                    std::size_t est = revYoung[e].size();
                    for (uint32_t sid : revOld[e]) {
                        if (est > g->size()) break;
                        est += sets[sid].keys.size();
                    }
                    if (est > g->size()) {
                        r.mode = Mode::SlotList;
                        r.keyMask = 0;
                        r.probe = e;
                        r.list = g->data();
                        r.to = g->size();
                        return r;
                    }
                }
                if (e != NONE) {
                    // one element: split by its units (frozen sets, then young keys)
                    r.list = &elemIds[e];
                    r.unitsOuter = true;
                    r.to = revOld[e].size() + 1;
                }
                return r;
            }
            case Route::PayloadProj: {
                r.mode = Mode::Holders;
                r.keyMask = ri.keyMask;
                if (const auto* g = elems.lookupProjection(ri.proj, pv)) {
                    r.list = g->data();
                    r.to = g->size();
                }
                return r;
            }
        }
        return r;
    }

    iterator begin() const {
        return scan().begin();
    }
    iterator end() const {
        return scan().end();
    }

    std::vector<Range> partition() const {
        return scan().partition();
    }

    // ------------------------------------------------------------------ fingerprints (for batch-skip)

    /** Fingerprint of the element set of a key; 0 if the key is absent. Equal sets have equal fingerprints. */
    uint64_t keyFingerprint(const RamDomain* keyValues) const {
        uint32_t s = keys.find(keyValues);
        if (s == NONE) return 0;
        return slotFingerprint(s);
    }

    uint64_t slotFingerprint(uint32_t s) const {
        return keyState[s] == YOUNG ? youngFp[s] : sets[keyState[s]].fp;
    }

    /** Frozen set id of a key (NONE if absent or young). Keys with the same set id have equal sets. */
    uint32_t keySetId(const RamDomain* keyValues) const {
        uint32_t s = keys.find(keyValues);
        if (s == NONE || keyState[s] == YOUNG) return NONE;
        return keyState[s];
    }

    uint64_t setFingerprint(uint32_t setId) const {
        return sets[setId].fp;
    }

    /** Number of elements of a frozen set. */
    uint32_t setSize(uint32_t setId) const {
        return sets[setId].size;
    }

    // ------------------------------------------------------------------ writes

    bool insert(const t_tuple& t) {
        std::lock_guard<std::mutex> lock(writeMutex);
        RamDomain kv[Arity];
        RamDomain pv[Arity];
        splitTuple(t, kv, pv);
        uint32_t s = keySlot(kv);
        uint32_t e = elemId(pv);
        if (slotHas(s, e)) return false;
        if (keyState[s] != YOUNG) demote(s);
        auto& v = young[s];
        auto it = std::lower_bound(v.begin(), v.end(), e);
        if (it != v.end() && *it == e) return false;
        v.insert(it, e);
        added(s, e);
        return true;
    }

    /**
     * Insert all tuples of src (any iterable of tuples), then close the round: run the
     * generational pass. Called when no other thread uses this relation.
     */
    template <typename Src>
    void mergeFrom(const Src& src) {
        mergeFromAll(src);
    }

    /**
     * Fill an empty relation from several sources (the switch of Hybrid.h) and freeze every key
     * in the same round: no young reverse entries are made for the fill, and later changes go to
     * young parts on top of the frozen sets (cheap demotion), instead of all keys staying young,
     * each with its own full vector and reverse entries, for `age` rounds.
     */
    template <typename... Srcs>
    void fillFrozen(const Srcs&... srcs) {
        fillMode = gcOn && numTuples == 0 && keys.rows() == 0;
        mergeFromAll(srcs...);
        fillMode = false;
    }

    /** mergeFrom() of the union of several sources, as one round. */
    template <typename... Srcs>
    void mergeFromAll(const Srcs&... srcs) {
        const std::size_t T = mergeThreads((static_cast<std::size_t>(srcs.size()) + ...));
        // parts[t][owner]: (slot, element) pairs found by thread t for the keys of `owner`
        // (blocks of 64 slots, (slot / 64) % T, so owners do not share cache lines)
        std::vector<std::vector<std::vector<std::pair<uint32_t, uint32_t>>>> parts(
                T, std::vector<std::vector<std::pair<uint32_t, uint32_t>>>(T));
        // tuples whose key or element is new: kept (up to missCap per thread) and created below
        std::vector<std::vector<t_tuple>> misses(T);
        // past missCap a thread stops keeping misses: their keys and elements go straight into
        // thread-local stores, and after the new rows are created the sources are scanned again
        // for the tuples with a new key or element (no copy of a mostly-new source, e.g. the switch)
        const std::size_t kw = keyCols.size(), pw = payCols.size();
        std::vector<RowStore> lk, le;
        if (T > 1) {
            lk.reserve(T);
            le.reserve(T);
            for (std::size_t t = 0; t < T; t++) {
                lk.emplace_back(kw);
                le.emplace_back(pw);
            }
        }
        std::vector<char> spilled(T, 0);
        const std::size_t cap = T > 1 ? missCap : ~std::size_t(0);

        std::copy(times, times + 8, roundTimes0);
        tick();
        // 1. look up slots and element ids (read-only, in parallel over the source)
        auto lookup = [&](std::size_t t, const auto& tup) {
            t_tuple tt;
            for (std::size_t i = 0; i < Arity; i++) tt[i] = tup[i];
            RamDomain kv[Arity];
            RamDomain pv[Arity];
            splitTuple(tt, kv, pv);
            uint32_t s = keys.find(kv);
            uint32_t e = elems.find(pv);
            if (s == NONE || e == NONE) {
                if (!spilled[t]) {
                    misses[t].push_back(tt);
                    if (misses[t].size() >= cap) spilled[t] = 1;
                } else {
                    if (s == NONE) lk[t].findOrAdd(kv);
                    if (e == NONE) le[t].findOrAdd(pv);
                }
            } else {
                parts[t][(s >> 6) % T].emplace_back(s, e);
            }
        };
        (forEachPart(srcs, T, lookup), ...);
        tock(0);

        // 2. create the new keys and elements: in parallel for many misses (RowStore::bulkAdd),
        // else serially (the hash tables grow)
        std::size_t nMiss = 0;
        bool rescan = false;
        for (std::size_t t = 0; t < T; t++) {
            nMiss += misses[t].size();
            rescan = rescan || spilled[t];
        }
        if (T > 1 && (rescan || nMiss >= bulkNewMin)) {
            // dedupe first: each thread collects the distinct new keys and elements of its misses
            // (thread-local RowStores, usually far fewer rows than misses), those are added in
            // parallel, then every miss is looked up again
            runParallel(T, [&](std::size_t t) {
                RamDomain kv[Arity];
                RamDomain pv[Arity];
                for (const auto& tt : misses[t]) {
                    splitTuple(tt, kv, pv);
                    if (keys.find(kv) == NONE) lk[t].findOrAdd(kv);
                    if (elems.find(pv) == NONE) le[t].findOrAdd(pv);
                }
            });
            std::vector<std::size_t> ko(T + 1, 0), eo(T + 1, 0);
            for (std::size_t t = 0; t < T; t++) {
                ko[t + 1] = ko[t] + lk[t].rows();
                eo[t + 1] = eo[t] + le[t].rows();
            }
            auto rowAt = [](const std::vector<RowStore>& st, const std::vector<std::size_t>& o, std::size_t i) {
                std::size_t t = static_cast<std::size_t>(std::upper_bound(o.begin(), o.end(), i) - o.begin()) - 1;
                return st[t].row(static_cast<uint32_t>(i - o[t]));
            };
            const std::size_t k0 = keys.rows();
            keys.bulkAdd(ko[T], [&](std::size_t i) { return rowAt(lk, ko, i); }, T);
            const std::size_t k1 = keys.rows();
            keyState.resize(k1, YOUNG);
            young.resize(k1);
            youngFp.resize(k1, 0);
            lastChange.resize(k1, static_cast<uint32_t>(round));
            demotes.resize(k1, 0);
            youngGen.resize(k1, 0);
            base.resize(k1, NONE);
            for (std::size_t sl = k0; sl < k1; sl++) youngSlots.push_back(static_cast<uint32_t>(sl));
            const std::size_t e0 = elems.rows();
            elems.bulkAdd(eo[T], [&](std::size_t i) { return rowAt(le, eo, i); }, T);
            const std::size_t e1 = elems.rows();
            if (needReverse) {
                revOld.resize(e1);
                revYoung.resize(e1);
                for (std::size_t e = e0; e < e1; e++) elemIds.push_back(static_cast<uint32_t>(e));
            }
            std::vector<RowStore>().swap(lk);
            std::vector<RowStore>().swap(le);
            if (rescan) {
                // every tuple with a key or element created now (exactly the misses of step 1)
                for (auto& m : misses) std::vector<t_tuple>().swap(m);
                auto again = [&](std::size_t t, const auto& tup) {
                    t_tuple tt;
                    for (std::size_t i = 0; i < Arity; i++) tt[i] = tup[i];
                    RamDomain kv[Arity];
                    RamDomain pv[Arity];
                    splitTuple(tt, kv, pv);
                    const uint32_t sl = keys.find(kv);
                    const uint32_t e = elems.find(pv);
                    if (sl >= k0 || e >= e0) parts[t][(sl >> 6) % T].emplace_back(sl, e);
                };
                (forEachPart(srcs, T, again), ...);
            } else {
                runParallel(T, [&](std::size_t t) {
                    RamDomain kv[Arity];
                    RamDomain pv[Arity];
                    for (const auto& tt : misses[t]) {
                        splitTuple(tt, kv, pv);
                        const uint32_t sl = keys.find(kv);
                        const uint32_t e = elems.find(pv);
                        parts[t][(sl >> 6) % T].emplace_back(sl, e);
                    }
                    std::vector<t_tuple>().swap(misses[t]);
                });
            }
        }
        for (auto& m : misses) {
            RamDomain kv[Arity];
            RamDomain pv[Arity];
            for (const auto& tt : m) {
                splitTuple(tt, kv, pv);
                uint32_t s = keySlot(kv);
                uint32_t e = elemId(pv);
                parts[0][(s >> 6) % T].emplace_back(s, e);
            }
            std::vector<t_tuple>().swap(m);
        }
        tock(1);

        // 3. merge each key's new elements into its young set (in parallel, by key owner)
        std::vector<MergeLocal> local(T, MergeLocal(needReverse ? T : 0));
        auto mergeOwned = [&](std::size_t owner) {
            MergeLocal& L = local[owner];
            std::vector<uint32_t> fresh;
            // key s gets the sorted, distinct candidate elements [b, e)
            mergeMaxKey = 0;
            auto addKey = [&](uint32_t s, const uint32_t* b, const uint32_t* e) {
                if (static_cast<std::size_t>(e - b) > mergeMaxKey) mergeMaxKey = static_cast<std::size_t>(e - b);
                fresh.clear();
                for (const uint32_t* p = b; p != e; ++p) {
                    if (!slotHas(s, *p)) fresh.push_back(*p);
                }
                if (fresh.empty()) return;
                if (keyState[s] != YOUNG) demoteLocal(s, L);
                mergeInto(young[s], fresh);
                for (uint32_t x : fresh) {
                    youngFp[s] += setlayout::elemFingerprint(x);
                    if (needReverse && !fillMode) L.revAdds[(x >> 4) % T].emplace_back(x, s);
                }
                lastChange[s] = static_cast<uint32_t>(round);
                L.tuples += fresh.size();
                L.youngEntries += fresh.size();
            };
            std::size_t n = 0;
            for (std::size_t t = 0; t < T; t++) n += parts[t][owner].size();
            // the owner's slots: blocks b of 64 with b % T == owner; local index (b / T) * 64 + s % 64
            const std::size_t nLocal = ((keys.rows() >> 6) / T + 1) * 64;
            if (n >= countMin && n >= nLocal) {
                // many pairs: counting sort by slot, then sort each key's (short) element list
                std::vector<std::size_t> off(nLocal + 1, 0);
                auto loc = [&](uint32_t sl) { return ((sl >> 6) / T) * 64 + (sl & 63); };
                for (std::size_t t = 0; t < T; t++) {
                    for (const auto& pr : parts[t][owner]) off[loc(pr.first) + 1]++;
                }
                for (std::size_t k = 0; k < nLocal; k++) off[k + 1] += off[k];
                std::vector<uint32_t> el(n);
                {
                    std::vector<std::size_t> pos(off.begin(), off.end() - 1);
                    for (std::size_t t = 0; t < T; t++) {
                        for (const auto& pr : parts[t][owner]) el[pos[loc(pr.first)]++] = pr.second;
                        std::vector<std::pair<uint32_t, uint32_t>>().swap(parts[t][owner]);
                    }
                }
                for (std::size_t k = 0; k < nLocal; k++) {
                    if (off[k] == off[k + 1]) continue;
                    uint32_t* b = el.data() + off[k];
                    uint32_t* e = el.data() + off[k + 1];
                    std::sort(b, e);
                    e = std::unique(b, e);
                    const auto sl = static_cast<uint32_t>(((k >> 6) * T + owner) * 64 + (k & 63));
                    addKey(sl, b, e);
                }
                return;
            }
            std::vector<std::pair<uint32_t, uint32_t>> pairs;
            pairs.reserve(n);
            for (std::size_t t = 0; t < T; t++) {
                pairs.insert(pairs.end(), parts[t][owner].begin(), parts[t][owner].end());
                std::vector<std::pair<uint32_t, uint32_t>>().swap(parts[t][owner]);
            }
            std::sort(pairs.begin(), pairs.end());
            pairs.erase(std::unique(pairs.begin(), pairs.end()), pairs.end());
            std::vector<uint32_t> run;
            for (std::size_t i = 0; i < pairs.size();) {
                const uint32_t s = pairs[i].first;
                run.clear();
                for (; i < pairs.size() && pairs[i].first == s; i++) run.push_back(pairs[i].second);
                addKey(s, run.data(), run.data() + run.size());
            }
        };
        if (T > 1 && mergeSplitOn()) {
            mergeSplit(T, parts, local);
        } else if (mergeStatsOn() && T > 1) {
            // SOUFFLE_SETLAYOUT_MERGE_STATS=1 (diagnosis): per call of the merge step, the wall, the
            // owners' mean and longest time, pairs of the longest owner and the largest key's pairs
            std::vector<double> ot(T, 0);
            std::vector<std::size_t> on(T, 0), okey(T, 0);
            const auto w0 = std::chrono::steady_clock::now();
            runParallel(T, [&](std::size_t owner) {
                const auto t0 = std::chrono::steady_clock::now();
                std::size_t n = 0;
                for (std::size_t t = 0; t < T; t++) n += parts[t][owner].size();
                on[owner] = n;
                mergeOwned(owner);
                ot[owner] = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                okey[owner] = mergeMaxKey;
            });
            const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - w0).count();
            std::size_t mx = 0;
            double sum = 0;
            for (std::size_t o = 0; o < T; o++) {
                sum += ot[o];
                if (ot[o] > ot[mx]) mx = o;
            }
            std::size_t ntot = 0, kmax = 0;
            for (std::size_t o = 0; o < T; o++) {
                ntot += on[o];
                kmax = std::max(kmax, okey[o]);
            }
            std::fprintf(stderr,
                    "setlayout-merge %s round %zu T %zu pairs %zu wall %.5f mean %.5f max %.5f maxowner_pairs %zu "
                    "maxowner_keymax %zu keymax %zu\n",
                    name.c_str(), round, T, ntot, wall, sum / static_cast<double>(T), ot[mx], on[mx], okey[mx], kmax);
        } else {
            runParallel(T, mergeOwned);
        }
        tock(2);

        // 4. book-keeping that touches shared state
        roundIn = (static_cast<std::size_t>(srcs.size()) + ...);
        roundFresh = 0;
        roundDem = 0;
        std::vector<uint32_t> demotedSlots;
        for (auto& L : local) {
            roundFresh += L.tuples;
            roundDem += L.demoted.size();
            numTuples += L.tuples;
            youngEntries += L.youngEntries;
            for (auto [s, sid] : L.demoted) {
                (void)sid;  // the set stays referenced as the key's base
                demotedSlots.push_back(s);
                stats.demotions++;
            }
        }
        // the split merge step demotes keys on whichever thread runs them: slot order keeps the
        // young list independent of the schedule (the owner path gave owner, then slot order)
        if (T > 1 && mergeSplitOn()) std::sort(demotedSlots.begin(), demotedSlots.end());
        youngSlots.insert(youngSlots.end(), demotedSlots.begin(), demotedSlots.end());
        tock(3);
        // 5. young reverse lists, in parallel by element owner ((e / 16) % T)
        if (needReverse) {
            runParallel(T, [&](std::size_t owner) {
                for (auto& L : local) {
                    for (auto [e, s] : L.revAdds[owner]) revYoung[e].push_back(YRef{s, youngGen[s]});
                }
            });
        }
        tock(4);
        endRound();
    }

    /** Close a round: age keys and run the generational pass. */
    void endRound() {
        round++;
        stats.rounds++;
        if (!verdictPath.empty() && round == sampleRound) writeVerdict("sample");
        double before[8];
        std::copy(times, times + 8, before);
        if (gcOn) gc();
        if (logOn) log();
        if (timesOn) {
            // slow rounds: one line with this round's phase seconds (mergeFrom phases 0-4 were
            // recorded before endRound; roundTimes0 holds their values at the start of mergeFrom)
            double d[8];
            double tot = 0;
            for (int i = 0; i < 8; i++) {
                d[i] = times[i] - roundTimes0[i];
                tot += d[i];
            }
            (void)before;
            if (tot >= roundMin) {
                std::fprintf(stderr,
                        "setlayout-round %s round %zu keys %zu elems %zu in %zu fresh %zu demoted %zu young %zu "
                        "lookup %.4f number %.4f merge %.4f book "
                        "%.4f revadd %.4f gc-promote %.4f gc-prune %.4f gc-free %.4f total %.4f\n",
                        name.c_str(), round, keys.rows(), elems.rows(), roundIn, roundFresh, roundDem,
                        youngSlots.size(), d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], tot);
                roundIn = roundFresh = roundDem = 0;
            }
            std::copy(times, times + 8, roundTimes0);  // a round without mergeFrom starts from here
        }
    }

    void purge() {
        std::lock_guard<std::mutex> lock(writeMutex);
        if (timesOn && stats.rounds > 0) {
            double tot = 0;
            for (double x : times) tot += x;
            std::fprintf(stderr,
                    "setlayout-purge %s rounds %zu lookup %.3f number %.3f merge %.3f book %.3f revadd %.3f "
                    "gc-promote %.3f gc-prune %.3f gc-free %.3f total %.3f\n",
                    name.c_str(), static_cast<std::size_t>(stats.rounds), times[0], times[1], times[2], times[3],
                    times[4], times[5], times[6], times[7], tot);
        }
        if (!verdictPath.empty() && !finalWritten && numTuples > 0) {
            writeVerdict("final");  // intermediate relations are purged before the program ends
            finalWritten = true;
        }
        keys.clear();
        elems.clear();
        keyState.clear();
        keyState.shrink_to_fit();
        young.clear();
        young.shrink_to_fit();
        youngFp.clear();
        youngFp.shrink_to_fit();
        lastChange.clear();
        lastChange.shrink_to_fit();
        demotes.clear();
        demotes.shrink_to_fit();
        youngSlots.clear();
        youngSlots.shrink_to_fit();
        sets.clear();
        sets.shrink_to_fit();
        arena.clear();
        arena.shrink_to_fit();
        intern.clear();
        revOld.clear();
        revOld.shrink_to_fit();
        revYoung.clear();
        revYoung.shrink_to_fit();
        youngGen.clear();
        youngGen.shrink_to_fit();
        base.clear();
        base.shrink_to_fit();
        staleYoung = 0;
        elemIds.clear();
        elemIds.shrink_to_fit();
        numTuples = 0;
        youngEntries = 0;
        deadEntries = 0;
    }

    // ------------------------------------------------------------------ statistics

    struct Snapshot {
        std::size_t tuples, keys, elems, youngKeys, oldKeys, youngEntries, liveSets, deadSets, liveSetEntries,
                deadSetEntries, freedSets, memoryBytes;
    };

    Snapshot snapshot() const {
        Snapshot sn{};
        sn.tuples = numTuples;
        sn.keys = keys.rows();
        sn.elems = elems.rows();
        sn.youngKeys = youngSlots.size();
        sn.oldKeys = keys.rows() - youngSlots.size();
        sn.youngEntries = youngEntries;
        // references from young keys on a base do not make a set live for these counts
        std::vector<std::size_t> baseRefs(sets.size(), 0);
        for (uint32_t s : youngSlots) {
            if (base[s] != NONE) baseRefs[base[s]]++;
        }
        for (std::size_t i = 0; i < sets.size(); i++) {
            const auto& st = sets[i];
            if (st.freed) {
                sn.freedSets++;
            } else if (st.refs > baseRefs[i]) {
                sn.liveSets++;
                sn.liveSetEntries += st.size;
            } else if (st.refs == 0) {
                sn.deadSets++;
                sn.deadSetEntries += st.size;
            }
        }
        sn.memoryBytes = memoryBytes();
        return sn;
    }

    std::size_t memoryBytes() const {
        std::size_t b = keys.memoryBytes() + elems.memoryBytes();
        b += keyState.capacity() * 4 + lastChange.capacity() * 4 + youngFp.capacity() * 8 +
             youngSlots.capacity() * 4 + young.capacity() * sizeof(std::vector<uint32_t>);
        for (const auto& v : young) b += v.capacity() * 4;
        b += sets.capacity() * sizeof(FrozenSet) + intern.memoryBytes();
        b += arena.capacity() * 4;
        for (const auto& st : sets) b += st.keys.capacity() * 4;
        b += revOld.capacity() * sizeof(std::vector<uint32_t>) +
             revYoung.capacity() * sizeof(std::vector<YRef>) + youngGen.capacity() * 4;
        for (const auto& v : revOld) b += v.capacity() * 4;
        for (const auto& v : revYoung) b += v.capacity() * sizeof(YRef);
        return b;
    }

    const setlayout::Stats& getStats() const {
        return stats;
    }

    void printStatistics(std::ostream& o) const {
        auto sn = snapshot();
        o << " arity " << Arity << " setlayout keys " << keyCols.size() << " tuples " << sn.tuples << " keys "
          << sn.keys << " elements " << sn.elems << " young keys " << sn.youngKeys << " old keys " << sn.oldKeys
          << " live sets " << sn.liveSets << " set entries " << sn.liveSetEntries << " young entries "
          << sn.youngEntries << " bytes " << sn.memoryBytes << "\n";
    }

    void log() const {
        auto sn = snapshot();
        std::fprintf(stderr,
                "setlayout %s round %zu tuples %zu keys %zu elems %zu young_keys %zu old_keys %zu "
                "young_entries %zu live_sets %zu live_set_entries %zu dead_sets %zu dead_set_entries %zu "
                "freed_sets %zu arena %zu promoted %zu demoted %zu intern_hits %zu promoted_total %zu demoted_total %zu bytes %zu\n",
                name.c_str(), round, sn.tuples, sn.keys, sn.elems, sn.youngKeys, sn.oldKeys, sn.youngEntries,
                sn.liveSets, sn.liveSetEntries, sn.deadSets, sn.deadSetEntries, sn.freedSets, arena.size(),
                stats.promotions - lastLogged.promotions, stats.demotions - lastLogged.demotions,
                stats.internHits - lastLogged.internHits, stats.promotions, stats.demotions, sn.memoryBytes);
        lastLogged = stats;
    }

    /** Full self-check of all invariants (for tests). Returns an empty string when consistent. */
    std::string check() const {
        std::size_t tuples = 0;
        std::size_t ye = 0;
        std::size_t ys = 0;
        std::vector<std::size_t> refs(sets.size(), 0);
        for (uint32_t s = 0; s < keys.rows(); s++) {
            const uint32_t *b, *e, *b2, *e2;
            span2(s, b, e, b2, e2);
            if (b == e && b2 == e2) return "empty key set";
            if (!std::is_sorted(b, e) || std::adjacent_find(b, e) != e) return "set not strictly sorted";
            if (!std::is_sorted(b2, e2) || std::adjacent_find(b2, e2) != e2) return "set not strictly sorted";
            for (auto* p = b2; p != e2; ++p) {
                if (std::binary_search(b, e, *p)) return "young part overlaps base";
            }
            tuples += (e - b) + (e2 - b2);
            uint64_t fp = 0;
            for (auto* p = b; p != e; ++p) fp += setlayout::elemFingerprint(*p);
            for (auto* p = b2; p != e2; ++p) fp += setlayout::elemFingerprint(*p);
            if (fp != slotFingerprint(s)) return "fingerprint mismatch";
            if (keyState[s] == YOUNG) {
                ys++;
                ye += young[s].size();
                if (base[s] != NONE) {
                    if (sets[base[s]].freed) return "freed base";
                    refs[base[s]]++;
                }
            } else {
                refs[keyState[s]]++;
                if (!young[s].empty()) return "old key with young storage";
            }
        }
        if (tuples != numTuples) return "tuple count mismatch";
        if (ye != youngEntries) return "young entry count mismatch";
        if (ys != youngSlots.size()) return "young slot list mismatch";
        std::size_t dead = 0;
        for (std::size_t i = 0; i < sets.size(); i++) {
            if (refs[i] != sets[i].refs) return "set refcount mismatch";
            if (sets[i].freed && (sets[i].refs != 0 || sets[i].size != 0)) return "freed set in use";
            if (!sets[i].freed && sets[i].refs == 0) dead += sets[i].size;
            if (!sets[i].freed && sets[i].off + sets[i].size > arena.size()) return "set outside arena";
        }
        if (dead != deadEntries) return "dead entry count mismatch";
        if (needReverse) {
            for (const auto& v : revOld) {
                for (uint32_t sid : v) {
                    if (sets[sid].freed) return "freed set in reverse index";
                }
            }
        }
        if (needReverse) {
            // every (slot, e) pair appears exactly once through holders()
            for (uint32_t e = 0; e < elems.rows(); e++) {
                std::vector<uint32_t> hs;
                holders(e, [&](uint32_t s) { hs.push_back(s); });
                std::sort(hs.begin(), hs.end());
                if (std::adjacent_find(hs.begin(), hs.end()) != hs.end()) return "duplicate holder";
                for (uint32_t s : hs) {
                    if (!slotHas(s, e)) return "holder without element";
                }
                std::size_t cnt = 0;
                for (uint32_t s = 0; s < keys.rows(); s++) {
                    cnt += slotHas(s, e) ? 1 : 0;
                }
                if (cnt != hs.size()) return "missing holder";
            }
        }
        return "";
    }

    /** Rounds a key must stay unchanged before it is frozen (default 8, env SOUFFLE_SETLAYOUT_AGE). */
    void setAge(std::size_t a) {
        age = a;
    }

    /** Stale young reverse entries tolerated beyond half the live ones (default 65536). */
    void setStaleMin(std::size_t n) {
        staleMin = n;
    }

    void setPolicy(Policy p) {
        policy = p;
    }

    /** Fewest misses / promotions handled by the parallel bulk paths (SOUFFLE_SETLAYOUT_BULK_MIN; 0: never). */
    void setBulkMin(std::size_t n) {
        bulkNewMin = n == 0 ? ~std::size_t(0) : n;
    }

    /** Fewest (slot, element) pairs of one owner that a merge buckets by slot instead of sorting (default 65536). */
    void setCountMin(std::size_t n) {
        countMin = n;
    }

    /** Misses a thread keeps in a merge before it switches to the rescan path (default 2^20). */
    void setMissCap(std::size_t n) {
        missCap = std::max<std::size_t>(1, n);
    }

    /** Smallest merge that runs in parallel (default 4096, env SOUFFLE_SETLAYOUT_PAR_MIN). */
    void setParMin(std::size_t n) {
        parMin = n;
    }

    std::size_t youngKeyCount() const {
        return youngSlots.size();
    }

private:
    struct RouteInfo {
        Route route = Route::Scan;
        std::size_t proj = 0;
        uint64_t keyMask = 0;
        uint64_t payMask = 0;
        bool allPayload = false;
        bool keyAlt = false;  // PayloadExact with some key columns bound: keys projection `proj` as alternative
    };

    /** A frozen set: elements arena[off .. off+size), sorted. Frozen sets are never moved or freed. */
    struct FrozenSet {
        std::size_t off = 0;
        uint32_t size = 0;
        uint64_t fp = 0;
        std::size_t refs = 0;
        bool freed = false;          // dead and removed from the arena, the intern table and revOld
        std::vector<uint32_t> keys;  // slots that held this set (lazy: valid iff keyState[slot] == id)
    };

    RouteInfo makeRoute(const std::string& sig) {
        assert(sig.size() == Arity);
        RouteInfo ri;
        std::vector<std::size_t> boundKey;
        std::vector<std::size_t> boundPay;
        for (std::size_t j = 0; j < keyCols.size(); j++) {
            if (sig[keyCols[j]] != '0') {
                boundKey.push_back(j);
                ri.keyMask |= uint64_t(1) << j;
            }
        }
        for (std::size_t j = 0; j < payCols.size(); j++) {
            if (sig[payCols[j]] != '0') {
                boundPay.push_back(j);
                ri.payMask |= uint64_t(1) << j;
            }
        }
        ri.allPayload = boundPay.size() == payCols.size();
        if (boundKey.size() == keyCols.size()) {
            ri.route = Route::Key;
            ri.keyMask = 0;
        } else if (ri.allPayload) {
            ri.route = Route::PayloadExact;
            ri.payMask = 0;
            needReverse = true;
            if (!boundKey.empty()) {
                ri.keyAlt = true;
                ri.proj = keys.addProjection(boundKey);
            }
        } else if (!boundKey.empty()) {
            ri.route = Route::KeyProj;
            ri.proj = keys.addProjection(boundKey);
        } else if (!boundPay.empty()) {
            ri.route = Route::PayloadProj;
            ri.proj = elems.addProjection(boundPay);
            ri.payMask = 0;
            needReverse = true;
        } else {
            ri.route = Route::Scan;
        }
        return ri;
    }

    void splitTuple(const t_tuple& t, RamDomain* kv, RamDomain* pv) const {
        for (std::size_t j = 0; j < keyCols.size(); j++) kv[j] = t[keyCols[j]];
        for (std::size_t j = 0; j < payCols.size(); j++) pv[j] = t[payCols[j]];
    }

    /** The young storage or frozen set of s (for a young key on a base: only its added elements). */
    void span(uint32_t s, const uint32_t*& b, const uint32_t*& e) const {
        if (keyState[s] == YOUNG) {
            b = young[s].data();
            e = b + young[s].size();
        } else {
            setSpan(keyState[s], b, e);
        }
    }

    /** All elements of s as up to two disjoint sorted runs: [b, e) and [b2, e2) (the young part of a based key). */
    void span2(uint32_t s, const uint32_t*& b, const uint32_t*& e, const uint32_t*& b2, const uint32_t*& e2) const {
        if (keyState[s] != YOUNG) {
            setSpan(keyState[s], b, e);
            b2 = e2 = nullptr;
        } else if (base[s] != NONE) {
            setSpan(base[s], b, e);
            b2 = young[s].data();
            e2 = b2 + young[s].size();
        } else {
            b = young[s].data();
            e = b + young[s].size();
            b2 = e2 = nullptr;
        }
    }

    /** Whether key s holds element e. */
    bool slotHas(uint32_t s, uint32_t e) const {
        const uint32_t *b, *en, *b2, *e2;
        span2(s, b, en, b2, e2);
        return std::binary_search(b, en, e) || (b2 != e2 && std::binary_search(b2, e2, e));
    }

    /** Number of elements of key s. */
    std::size_t slotSize(uint32_t s) const {
        const uint32_t *b, *en, *b2, *e2;
        span2(s, b, en, b2, e2);
        return static_cast<std::size_t>((en - b) + (e2 - b2));
    }

    /** Whether key s holds frozen set sid, as its set or as the base of its young part. */
    bool holdsBase(uint32_t s, uint32_t sid) const {
        return keyState[s] == sid || (keyState[s] == YOUNG && base[s] == sid);
    }

    /**
     * Merge the sorted, new elements `fresh` into the sorted vector v, in place from the back
     * (no allocation while v has capacity; new ids are mostly larger, so few elements move).
     */
    static void mergeInto(std::vector<uint32_t>& v, const std::vector<uint32_t>& fresh) {
        const std::size_t n = v.size(), m = fresh.size();
        if (n + m > v.capacity()) v.reserve(n + m + (n + m) / 8);
        v.resize(n + m);
        std::size_t i = n, j = m, k = n + m;
        while (j > 0) {
            if (i > 0 && v[i - 1] > fresh[j - 1]) {
                v[--k] = v[--i];
            } else {
                v[--k] = fresh[--j];
            }
        }
    }

    void setSpan(uint32_t sid, const uint32_t*& b, const uint32_t*& e) const {
        b = arena.data() + sets[sid].off;
        e = b + sets[sid].size;
    }

    /** Calls f(slot) for every key holding element e, each exactly once. */
    template <typename F>
    void holders(uint32_t e, F&& f) const {
        for (uint32_t sid : revOld[e]) {
            const FrozenSet& st = sets[sid];
            if (st.refs == 0) continue;
            for (uint32_t s : st.keys) {
                if (holdsBase(s, sid)) f(s);
            }
        }
        for (const YRef& y : revYoung[e]) {
            if (keyState[y.s] == YOUNG && youngGen[y.s] == y.gen) f(y.s);
        }
    }

    uint32_t keySlot(const RamDomain* kv) {
        auto [s, created] = keys.findOrAdd(kv);
        if (created) {
            keyState.push_back(YOUNG);
            young.emplace_back();
            youngFp.push_back(0);
            lastChange.push_back(static_cast<uint32_t>(round));
            demotes.push_back(0);
            youngGen.push_back(0);
            base.push_back(NONE);
            youngSlots.push_back(s);
        }
        return s;
    }

    uint32_t elemId(const RamDomain* pv) {
        auto [e, created] = elems.findOrAdd(pv);
        if (created && needReverse) {
            revOld.emplace_back();
            revYoung.emplace_back();
            elemIds.push_back(e);
        }
        return e;
    }

    /** Book-keeping after element e was added to the young set of s. */
    void added(uint32_t s, uint32_t e) {
        youngFp[s] += setlayout::elemFingerprint(e);
        lastChange[s] = static_cast<uint32_t>(round);
        numTuples++;
        youngEntries++;
        if (needReverse) revYoung[e].push_back(YRef{s, youngGen[s]});
    }

    /** Per-thread results of the parallel part of mergeFrom. */
    struct MergeLocal {
        explicit MergeLocal(std::size_t owners) : revAdds(owners) {}
        std::size_t tuples = 0;
        std::size_t youngEntries = 0;
        std::vector<std::pair<uint32_t, uint32_t>> demoted;               // (slot, frozen set id)
        std::vector<std::vector<std::pair<uint32_t, uint32_t>>> revAdds;  // by element owner: (e, slot)
    };

    /** Threads for a merge of n tuples: 1 below SOUFFLE_SETLAYOUT_PAR_MIN (default 4096) tuples. */
    std::size_t mergeThreads(std::size_t n) const {
#ifdef _OPENMP
        if (n < parMin) return 1;
        return static_cast<std::size_t>(std::max(1, roundTeam()));
#else
        (void)n;
        return 1;
#endif
    }

    static inline thread_local std::size_t mergeMaxKey = 0;

    /**
     * SOUFFLE_SETLAYOUT_MERGE_SPLIT=0: the merge step runs each owner's keys on the owner's thread (old).
     * By default the owners only group their pairs by key; the keys are then merged by a dynamic
     * loop over pieces of about equal pair counts (total / (32 T)). Keys are owned in blocks of 64 slots, and keys
     * created together are often all heavy (kafka-ci, 64 threads: rounds where one owner got 14 keys
     * of ~15K pairs and all others none; 0.4 s of the 0.7 s of per-round merge wall was waiting).
     */
    static bool mergeSplitOn() {
        static const bool on = [] {
            const char* e = std::getenv("SOUFFLE_SETLAYOUT_MERGE_SPLIT");
            return e == nullptr || std::string(e) != "0";
        }();
        return on;
    }

    /** One key's candidate elements: el[b, e) of an owner (not yet sorted for the counting path). */
    struct KeyRun {
        uint32_t slot;
        uint32_t sorted;
        std::size_t b, e;
    };

    /** Step 3 of mergeFromAll with mergeSplitOn(): group by key per owner, then merge keys by pieces. */
    void mergeSplit(std::size_t T, std::vector<std::vector<std::vector<std::pair<uint32_t, uint32_t>>>>& parts,
            std::vector<MergeLocal>& local) {
        std::vector<std::vector<uint32_t>> el(T);
        std::vector<std::vector<KeyRun>> runs(T);
        const std::size_t nLocal = ((keys.rows() >> 6) / T + 1) * 64;
        runParallel(T, [&](std::size_t owner) {
            std::size_t n = 0;
            for (std::size_t t = 0; t < T; t++) n += parts[t][owner].size();
            if (n == 0) return;
            auto& E = el[owner];
            auto& R = runs[owner];
            if (n >= countMin && n >= nLocal) {
                // counting sort by slot (as the owner path)
                std::vector<std::size_t> off(nLocal + 1, 0);
                auto loc = [&](uint32_t sl) { return ((sl >> 6) / T) * 64 + (sl & 63); };
                for (std::size_t t = 0; t < T; t++) {
                    for (const auto& pr : parts[t][owner]) off[loc(pr.first) + 1]++;
                }
                for (std::size_t k = 0; k < nLocal; k++) off[k + 1] += off[k];
                E.resize(n);
                {
                    std::vector<std::size_t> pos(off.begin(), off.end() - 1);
                    for (std::size_t t = 0; t < T; t++) {
                        for (const auto& pr : parts[t][owner]) E[pos[loc(pr.first)]++] = pr.second;
                        std::vector<std::pair<uint32_t, uint32_t>>().swap(parts[t][owner]);
                    }
                }
                for (std::size_t k = 0; k < nLocal; k++) {
                    if (off[k] == off[k + 1]) continue;
                    const auto sl = static_cast<uint32_t>(((k >> 6) * T + owner) * 64 + (k & 63));
                    R.push_back(KeyRun{sl, 0, off[k], off[k + 1]});
                }
                return;
            }
            std::vector<std::pair<uint32_t, uint32_t>> pairs;
            pairs.reserve(n);
            for (std::size_t t = 0; t < T; t++) {
                pairs.insert(pairs.end(), parts[t][owner].begin(), parts[t][owner].end());
                std::vector<std::pair<uint32_t, uint32_t>>().swap(parts[t][owner]);
            }
            std::sort(pairs.begin(), pairs.end());
            pairs.erase(std::unique(pairs.begin(), pairs.end()), pairs.end());
            E.resize(pairs.size());
            for (std::size_t i = 0; i < pairs.size();) {
                const uint32_t s = pairs[i].first;
                const std::size_t b = i;
                for (; i < pairs.size() && pairs[i].first == s; i++) E[i] = pairs[i].second;
                R.push_back(KeyRun{s, 1, b, i});
            }
        });
        // pieces of about total / (T * 32) pairs (whole keys; T * 8 left the fill round of kafka-ci,
        // 1.7G pairs, with 8 pieces per thread and a 0.3 s tail)
        struct Piece {
            uint32_t owner;
            std::size_t rb, re;
        };
        std::size_t total = 0;
        for (std::size_t o = 0; o < T; o++) total += el[o].size();
        const std::size_t target = std::max<std::size_t>(total / (T * 32) + 1, 1024);
        std::vector<Piece> pieces;
        for (std::size_t o = 0; o < T; o++) {
            std::size_t acc = 0, start = 0;
            for (std::size_t r = 0; r < runs[o].size(); r++) {
                acc += runs[o][r].e - runs[o][r].b;
                if (acc >= target) {
                    pieces.push_back(Piece{static_cast<uint32_t>(o), start, r + 1});
                    start = r + 1;
                    acc = 0;
                }
            }
            if (start < runs[o].size()) pieces.push_back(Piece{static_cast<uint32_t>(o), start, runs[o].size()});
        }
        const bool timed = mergeStatsOn();
        const auto w0 = std::chrono::steady_clock::now();
#ifdef _OPENMP
#pragma omp parallel num_threads(static_cast<int>(T))
#endif
        {
#ifdef _OPENMP
            const auto tid = static_cast<std::size_t>(omp_get_thread_num());
#else
            const std::size_t tid = 0;
#endif
            MergeLocal& L = local[tid];
            std::vector<uint32_t> fresh;
#ifdef _OPENMP
#pragma omp for schedule(dynamic, 1)
#endif
            for (std::size_t p = 0; p < pieces.size(); p++) {
                const Piece& pc = pieces[p];
                auto& E = el[pc.owner];
                for (std::size_t r = pc.rb; r < pc.re; r++) {
                    const KeyRun& kr = runs[pc.owner][r];
                    uint32_t* b = E.data() + kr.b;
                    uint32_t* e = E.data() + kr.e;
                    if (kr.sorted == 0) {
                        std::sort(b, e);
                        e = std::unique(b, e);
                    }
                    const uint32_t s = kr.slot;
                    fresh.clear();
                    for (const uint32_t* q = b; q != e; ++q) {
                        if (!slotHas(s, *q)) fresh.push_back(*q);
                    }
                    if (fresh.empty()) continue;
                    if (keyState[s] != YOUNG) demoteLocal(s, L);
                    mergeInto(young[s], fresh);
                    for (uint32_t x : fresh) {
                        youngFp[s] += setlayout::elemFingerprint(x);
                        if (needReverse && !fillMode) L.revAdds[(x >> 4) % T].emplace_back(x, s);
                    }
                    lastChange[s] = static_cast<uint32_t>(round);
                    L.tuples += fresh.size();
                    L.youngEntries += fresh.size();
                }
            }
        }
        if (timed) {
            std::fprintf(stderr, "setlayout-merge-split %s round %zu T %zu pairs %zu pieces %zu wall %.5f\n",
                    name.c_str(), round, T, total, pieces.size(),
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - w0).count());
        }
    }
    static bool mergeStatsOn() {
        static const bool on = std::getenv("SOUFFLE_SETLAYOUT_MERGE_STATS") != nullptr;
        return on;
    }

    template <typename F>
    static void runParallel(std::size_t T, F&& f) {
        if (T == 1) {
            f(0);
            return;
        }
#ifdef _OPENMP
#pragma omp parallel for schedule(static, 1) num_threads(static_cast<int>(T))
        for (std::size_t t = 0; t < T; t++) {
            f(t);
        }
#else
        for (std::size_t t = 0; t < T; t++) f(t);
#endif
    }

    template <typename S, typename = void>
    struct HasPartition : std::false_type {};
    template <typename S>
    struct HasPartition<S, std::void_t<decltype(std::declval<const S&>().partition())>> : std::true_type {};

    /** Calls f(thread, tuple) for every tuple of src; in parallel over src.partition() if it has one. */
    template <typename Src, typename F>
    static void forEachPart(const Src& src, std::size_t T, F&& f) {
        if constexpr (HasPartition<Src>::value) {
            if (T > 1) {
                auto chunks = src.partition();
#ifdef _OPENMP
#pragma omp parallel for schedule(dynamic, 1) num_threads(static_cast<int>(T))
#endif
                for (std::size_t c = 0; c < chunks.size(); c++) {
#ifdef _OPENMP
                    const std::size_t t = static_cast<std::size_t>(omp_get_thread_num());
#else
                    const std::size_t t = 0;
#endif
                    for (const auto& tup : chunks[c]) f(t, tup);
                }
                return;
            }
        }
        for (const auto& tup : src) f(0, tup);
    }

    /** demote() for the parallel merge: shared counters are left to the caller (via L). */
    void demoteLocal(uint32_t s, MergeLocal& L) {
        const uint32_t sid = keyState[s];
        // the frozen set stays the key's base (still referenced, still in the reverse index via
        // its key list); young storage holds only the elements added from now on
        base[s] = sid;
        young[s].clear();
        youngFp[s] = sets[sid].fp;
        keyState[s] = YOUNG;
        youngGen[s]++;
        if (demotes[s] < 255) demotes[s]++;
        L.demoted.emplace_back(s, sid);
    }

    /** An old key is about to change: copy its frozen set into young storage. */
    void demote(uint32_t s) {
        const uint32_t sid = keyState[s];
        base[s] = sid;  // as demoteLocal: the frozen set becomes the base
        young[s].clear();
        youngFp[s] = sets[sid].fp;
        keyState[s] = YOUNG;
        youngGen[s]++;
        if (demotes[s] < 255) demotes[s]++;
        youngSlots.push_back(s);
        stats.demotions++;
    }

    void gc() {
        tick();
        std::vector<uint32_t> stillYoung;
        std::vector<uint32_t> due;
        // merges since the last change of s (round was already advanced); a fill freezes all
        auto isYoung = [&](uint32_t s) { return !fillMode && round - 1 - lastChange[s] < requiredAge(s); };
        const std::size_t TY = youngSlots.size() >= (std::size_t(1) << 16) ? mergeThreads(youngSlots.size()) : 1;
        if (TY > 1) {
            // a scan of millions of young slots (a random read of lastChange each) on the main
            // thread alone while the team waited (kafka-ci, 64 threads: about 0.26 s): contiguous
            // pieces in parallel, joined in order (the same lists as the serial scan)
            std::vector<std::vector<uint32_t>> py(TY), pd(TY);
            const std::size_t N = youngSlots.size();
            runParallel(TY, [&](std::size_t t) {
                for (std::size_t i = t * N / TY; i < (t + 1) * N / TY; i++) {
                    const uint32_t s = youngSlots[i];
                    (isYoung(s) ? py[t] : pd[t]).push_back(s);
                }
            });
            std::size_t ny = 0, nd = 0;
            for (std::size_t t = 0; t < TY; t++) {
                ny += py[t].size();
                nd += pd[t].size();
            }
            stillYoung.reserve(ny);
            due.reserve(nd);
            for (std::size_t t = 0; t < TY; t++) {
                stillYoung.insert(stillYoung.end(), py[t].begin(), py[t].end());
                due.insert(due.end(), pd[t].begin(), pd[t].end());
            }
        } else {
            for (uint32_t s : youngSlots) {
                if (isYoung(s)) {
                    stillYoung.push_back(s);
                } else {
                    due.push_back(s);
                }
            }
        }
        // based keys: merge base and young part into young storage first (in parallel when many);
        // their young reverse entries cover only the young part, so the stale count is corrected after
        std::vector<uint32_t> based;
        for (uint32_t s : due) {
            if (base[s] != NONE) based.push_back(s);
        }
        std::size_t flatBase = 0;
        if (!based.empty()) {
            std::vector<uint32_t> baseOf(based.size());
            for (std::size_t i = 0; i < based.size(); i++) baseOf[i] = base[based[i]];
            const std::size_t TF = mergeThreads(based.size() * 64);
            runParallel(TF, [&](std::size_t t) {
                for (std::size_t i = t; i < based.size(); i += TF) {
                    const uint32_t s = based[i];
                    const uint32_t* b;
                    const uint32_t* e;
                    setSpan(baseOf[i], b, e);
                    std::vector<uint32_t> full(static_cast<std::size_t>(e - b) + young[s].size());
                    std::merge(b, e, young[s].begin(), young[s].end(), full.begin());
                    young[s].swap(full);
                    base[s] = NONE;
                }
            });
            for (uint32_t sid : baseOf) {
                flatBase += sets[sid].size;
                if (--sets[sid].refs == 0) deadEntries += sets[sid].size;
            }
            youngEntries += flatBase;
        }
        const std::size_t T = mergeThreads(due.size());
        if (T > 1 && due.size() >= bulkNewMin) {
            promoteMany(due, T);
        } else {
            for (uint32_t s : due) promote(s);
        }
        if (needReverse) staleYoung -= flatBase;
        if (fillMode) staleYoung = 0;  // the fill made no young reverse entries
        youngSlots.swap(stillYoung);
        tock(5);
        // the promoted keys' young reverse entries are now stale (checked by generation on read);
        // compact all lists once stale entries outnumber half the live ones (amortised O(1) per entry)
        if (needReverse && staleYoung > youngEntries / staleDiv + staleMin) {
            const std::size_t T = mergeThreads(revYoung.size());
            runParallel(T, [&](std::size_t t) {
                for (std::size_t i = t; i < revYoung.size(); i += T) {
                    auto& v = revYoung[i];
                    v.erase(std::remove_if(v.begin(), v.end(),
                                    [&](const YRef& y) {
                                        return keyState[y.s] != YOUNG || youngGen[y.s] != y.gen;
                                    }),
                            v.end());
                    if (v.empty()) {
                        std::vector<YRef>().swap(v);
                    } else if (v.capacity() > 2 * v.size() + 16) {
                        // keep a quarter of slack: shrinking to fit made the next push copy the whole list
                        std::vector<YRef> nv;
                        nv.reserve(v.size() + v.size() / 4 + 16);
                        nv.insert(nv.end(), v.begin(), v.end());
                        v.swap(nv);
                    }
                }
            });
            staleYoung = 0;
        }
        tock(6);
        if (deadEntries > 0 && deadEntries * 4 >= arena.size()) freeDeadSets();
        tock(7);
    }

    /**
     * Free the frozen sets no key holds any more (when they are a quarter of the arena or more):
     * compact the arena, rebuild the intern table, and drop them from the reverse index. Also
     * drops stale entries from the key lists of the live sets. The arena copy, the key lists and
     * the reverse lists are done in parallel (kafka-ci, 64 threads: the reverse lists of a few
     * elements held by millions of sets kept one thread busy for about 0.4 s while the team
     * waited): a long reverse list is filtered in pieces by several threads. The result is the
     * same as a serial pass: live sets keep their order in the arena, lists keep their order.
     */
    void freeDeadSets() {
        const std::size_t NS = sets.size();
        const std::size_t T = mergeThreads(arena.size());
        // new offsets of the live sets (in set order, as before)
        std::vector<std::size_t> newOff(NS, 0);
        std::size_t live = 0;
        std::size_t nFreed = 0;
        for (uint32_t sid = 0; sid < NS; sid++) {
            const FrozenSet& st = sets[sid];
            if (st.freed) continue;
            if (st.refs == 0) {
                nFreed++;
                continue;
            }
            newOff[sid] = live;
            live += st.size;
        }
        std::vector<uint32_t> newArena(live);
        // elements of the sets freed now (marks; the reverse lists of these are filtered below)
        std::vector<char> touchedMark(needReverse ? revOld.size() : 0, 0);
        const int nt = static_cast<int>(T);
#pragma omp parallel for schedule(dynamic, 256) num_threads(nt) if (T > 1)
        for (std::size_t i = 0; i < NS; i++) {
            const auto sid = static_cast<uint32_t>(i);
            FrozenSet& st = sets[sid];
            if (st.freed) continue;
            const uint32_t* b = arena.data() + st.off;
            if (st.refs == 0) {
                if (needReverse) {
                    for (const uint32_t* p = b; p != b + st.size; ++p) {
                        if (__atomic_load_n(&touchedMark[*p], __ATOMIC_RELAXED) == 0) {
                            __atomic_store_n(&touchedMark[*p], 1, __ATOMIC_RELAXED);
                        }
                    }
                }
                std::vector<uint32_t>().swap(st.keys);
                continue;
            }
            std::copy(b, b + st.size, newArena.begin() + static_cast<std::ptrdiff_t>(newOff[sid]));
            if (needReverse) {
                auto& ks = st.keys;
                ks.erase(std::remove_if(ks.begin(), ks.end(), [&](uint32_t k) { return !holdsBase(k, sid); }),
                        ks.end());
                ks.shrink_to_fit();
            }
        }
        // book-keeping in set order (the freed flags are read by the reverse-list filter below)
        intern.clear();
        std::vector<std::vector<std::pair<uint64_t, uint32_t>>> internAdd(1);
        internAdd[0].reserve(NS - nFreed);
        for (uint32_t sid = 0; sid < NS; sid++) {
            FrozenSet& st = sets[sid];
            if (st.freed) continue;
            if (st.refs == 0) {
                st.freed = true;
                st.size = 0;
                st.off = 0;
                stats.setsFreed++;
                continue;
            }
            st.off = newOff[sid];
            internAdd[0].emplace_back(setlayout::mix64(st.fp), sid);
        }
        std::vector<std::size_t>().swap(newOff);
        arena.swap(newArena);
        std::vector<uint32_t>().swap(newArena);
        deadEntries = 0;
        // the intern table holds one entry per live set; its slot order does not matter (equal sets
        // are interned once, so a find has at most one match)
        if (T > 1 && internAdd[0].size() >= (std::size_t(1) << 16)) {
            // shards for the parallel insert
            std::vector<std::vector<std::pair<uint64_t, uint32_t>>> sh(T);
            const std::size_t n = internAdd[0].size();
            for (std::size_t t = 0; t < T; t++) {
                sh[t].assign(internAdd[0].begin() + static_cast<std::ptrdiff_t>(n * t / T),
                        internAdd[0].begin() + static_cast<std::ptrdiff_t>(n * (t + 1) / T));
            }
            std::vector<std::pair<uint64_t, uint32_t>>().swap(internAdd[0]);
            intern.bulkInsert(sh, [&](uint32_t id) { return setlayout::mix64(sets[id].fp); }, T);
        } else {
            for (auto [h, sid] : internAdd[0]) {
                intern.insert(h, sid, [&](uint32_t id) { return setlayout::mix64(sets[id].fp); });
            }
        }
        if (!needReverse) return;
        // the reverse lists of the touched elements: short lists one per item, long ones in pieces
        constexpr std::size_t PIECE = std::size_t(1) << 15;
        struct Item {
            uint32_t e;
            std::size_t lo, hi;  // piece [lo, hi) of a long list; hi == 0: the whole (short) list
        };
        std::vector<Item> items;
        std::vector<uint32_t> longLists;
        std::vector<std::size_t> first;  // items of long list l: [first[l], first[l + 1])
        for (std::size_t e = 0; e < touchedMark.size(); e++) {
            if (__atomic_load_n(&touchedMark[e], __ATOMIC_RELAXED) == 0) continue;
            const std::size_t n = revOld[e].size();
            if (T > 1 && n > 2 * PIECE) {
                longLists.push_back(static_cast<uint32_t>(e));
                first.push_back(items.size());
                for (std::size_t lo = 0; lo < n; lo += PIECE) {
                    items.push_back(Item{static_cast<uint32_t>(e), lo, std::min(n, lo + PIECE)});
                }
            } else {
                items.push_back(Item{static_cast<uint32_t>(e), 0, 0});
            }
        }
        std::vector<char>().swap(touchedMark);
        auto isFreed = [&](uint32_t sid) { return sets[sid].freed; };
        // kept entries of each piece of a long list
        std::vector<std::vector<uint32_t>> kept(items.size());
#pragma omp parallel for schedule(dynamic, 16) num_threads(nt) if (T > 1)
        for (std::size_t i = 0; i < items.size(); i++) {
            const Item& it = items[i];
            auto& v = revOld[it.e];
            if (it.hi == 0) {
                v.erase(std::remove_if(v.begin(), v.end(), isFreed), v.end());
                v.shrink_to_fit();
            } else {
                auto& k = kept[i];
                for (std::size_t j = it.lo; j < it.hi; j++) {
                    if (!isFreed(v[j])) k.push_back(v[j]);
                }
            }
        }
        // long lists: the pieces joined in order
        if (!longLists.empty()) {
            first.push_back(items.size());
            runParallel(std::min(T, longLists.size()), [&](std::size_t t) {
                const std::size_t TL = std::min(T, longLists.size());
                for (std::size_t l = t; l < longLists.size(); l += TL) {
                    std::size_t n = 0;
                    for (std::size_t i = first[l]; i < first[l + 1]; i++) n += kept[i].size();
                    std::vector<uint32_t> nv;
                    nv.reserve(n);
                    for (std::size_t i = first[l]; i < first[l + 1]; i++) {
                        nv.insert(nv.end(), kept[i].begin(), kept[i].end());
                        std::vector<uint32_t>().swap(kept[i]);
                    }
                    revOld[longLists[l]].swap(nv);
                }
            });
        }
    }

    /** Merges without change before key slot s is frozen. */
    std::size_t requiredAge(uint32_t s) const {
        switch (policy) {
            case Policy::Sticky: return demotes[s] > 0 ? std::size_t(-1) : age;
            case Policy::Double: return age << std::min<std::size_t>(demotes[s], 20);
            default: return age;
        }
    }

    /**
     * promote() of every slot in due, with T threads. Slots are sharded by the hash of their
     * fingerprint, so equal sets (and the existing set a slot may reuse) fall in one shard. The
     * lookups in the intern table (a compare of the whole set on a hit) run in parallel over the
     * slots, not the shards: many keys with one equal set (kafka: a million slots, one shard) held
     * one thread for about a second while the team waited. Each shard then picks, serially and
     * by fingerprint only, a representative for every new set; the slots are checked against their
     * representative in parallel, and a shard where a check fails (a fingerprint shared by two
     * different sets) is decided again exactly, as before. The result does not depend on T. New
     * sets get ids and arena space by shard (prefix sums), then the intern table and the reverse
     * index are filled in parallel.
     */
    void promoteMany(const std::vector<uint32_t>& due, std::size_t T) {
        constexpr unsigned SB = 10;
        constexpr std::size_t S = std::size_t(1) << SB;
        const int nt = static_cast<int>(T);
        const std::size_t N = due.size();
        auto shardOf = [&](uint32_t s) { return static_cast<std::size_t>(setlayout::mix64(youngFp[s]) >> (64 - SB)); };
        // the slots grouped by shard (in the order of due within a shard): slots of shard sh are
        // flat[shOff[sh], shOff[sh + 1])
        std::vector<std::size_t> shOff(S + 1, 0);
        std::vector<uint32_t> flat(N);
        {
            std::vector<uint16_t> shOfDue(N);
            for (std::size_t i = 0; i < N; i++) {
                shOfDue[i] = static_cast<uint16_t>(shardOf(due[i]));
                shOff[shOfDue[i] + 1]++;
            }
            for (std::size_t sh = 0; sh < S; sh++) shOff[sh + 1] += shOff[sh];
            std::vector<std::size_t> pos(shOff.begin(), shOff.end() - 1);
            for (std::size_t i = 0; i < N; i++) flat[pos[shOfDue[i]]++] = due[i];
        }
        // target of each slot: existing set id, or NONE - 1 - local index of a new set of its shard
        std::vector<uint32_t> tgt(N);
        auto findSet = [&](uint32_t s) {
            const std::vector<uint32_t>& v = young[s];
            const uint64_t fp = youngFp[s];
            return intern.find(setlayout::mix64(fp), [&](uint32_t id) {
                return sets[id].fp == fp && sets[id].size == v.size() &&
                       std::equal(v.begin(), v.end(), arena.begin() + sets[id].off);
            });
        };
#pragma omp parallel for schedule(dynamic, 256) num_threads(nt)
        for (std::size_t j = 0; j < N; j++) {
            tgt[j] = findSet(flat[j]);
        }
        // per shard: representative slot of each new set
        std::vector<std::vector<uint32_t>> newRep(S);
        std::vector<std::size_t> newEntries(S, 0);
        // exact choice of the representatives of one shard (the slots of a set not in the intern table
        // are compared with the earlier representatives of equal fingerprint)
        auto exactShard = [&](std::size_t sh) {
            auto& reps = newRep[sh];
            reps.clear();
            newEntries[sh] = 0;
            std::unordered_multimap<uint64_t, uint32_t> local;  // fingerprint -> index in reps
            for (std::size_t j = shOff[sh]; j < shOff[sh + 1]; j++) {
                if (tgt[j] != NONE) continue;  // an existing set
                const uint32_t s = flat[j];
                const std::vector<uint32_t>& v = young[s];
                const uint64_t fp = youngFp[s];
                std::size_t k = reps.size();
                auto [lb, ub] = local.equal_range(fp);
                for (auto it = lb; it != ub; ++it) {
                    if (young[reps[it->second]] == v) {
                        k = it->second;
                        break;
                    }
                }
                if (k == reps.size()) {
                    local.emplace(fp, static_cast<uint32_t>(k));
                    reps.push_back(s);
                    newEntries[sh] += v.size();
                }
                tgt[j] = static_cast<uint32_t>(NONE - 1 - k);
            }
        };
        std::vector<char> bad(S, 0);
#pragma omp parallel for schedule(dynamic, 1) num_threads(nt)
        for (std::size_t sh = 0; sh < S; sh++) {
            auto& reps = newRep[sh];
            std::unordered_map<uint64_t, uint32_t> local;  // fingerprint -> index in reps
            for (std::size_t j = shOff[sh]; j < shOff[sh + 1]; j++) {
                if (tgt[j] != NONE) continue;
                const uint32_t s = flat[j];
                auto [it, fresh] = local.emplace(youngFp[s], static_cast<uint32_t>(reps.size()));
                if (fresh) {
                    reps.push_back(s);
                    newEntries[sh] += young[s].size();
                }
                tgt[j] = static_cast<uint32_t>(NONE - 1 - it->second);
            }
        }
        // check every non-representative new-set slot against its representative, in parallel
#pragma omp parallel for schedule(dynamic, 256) num_threads(nt)
        for (std::size_t j = 0; j < N; j++) {
            const uint32_t t = tgt[j];
            if (t >= NONE || t < NONE - 1 - N) continue;  // an existing set
            const uint32_t s = flat[j];
            const std::size_t sh = shardOf(s);
            const uint32_t rep = newRep[sh][NONE - 1 - t];
            if (rep != s && young[rep] != young[s]) __atomic_store_n(&bad[sh], 1, __ATOMIC_RELAXED);
        }
        for (std::size_t sh = 0; sh < S; sh++) {
            if (bad[sh] == 0) continue;
            // undo the fingerprint-only choice of this shard and decide it exactly
            for (std::size_t j = shOff[sh]; j < shOff[sh + 1]; j++) {
                if (tgt[j] >= NONE - 1 - N && tgt[j] != NONE) tgt[j] = NONE;
            }
            exactShard(sh);
        }
        std::vector<std::size_t> sidBase(S + 1, 0), arenaBase(S + 1, 0);
        for (std::size_t sh = 0; sh < S; sh++) {
            sidBase[sh + 1] = sidBase[sh] + newRep[sh].size();
            arenaBase[sh + 1] = arenaBase[sh] + newEntries[sh];
        }
        const std::size_t sid0 = sets.size(), arena0 = arena.size();
        sets.resize(sid0 + sidBase[S]);
        arena.resize(arena0 + arenaBase[S]);
        std::vector<std::vector<std::pair<uint64_t, uint32_t>>> internAdd(S);
        // reverse index additions (element, set) by element owner e % T, per shard
        std::vector<std::vector<std::vector<std::pair<uint32_t, uint32_t>>>> revAdd(
                needReverse ? S : 0, std::vector<std::vector<std::pair<uint32_t, uint32_t>>>(T));
        struct Acc {
            std::size_t created = 0, hits = 0, stale = 0, entries = 0, revived = 0;
        };
        std::vector<Acc> acc(S);
#pragma omp parallel for schedule(dynamic, 1) num_threads(nt)
        for (std::size_t sh = 0; sh < S; sh++) {
            Acc& a = acc[sh];
            std::size_t off = arena0 + arenaBase[sh];
            for (std::size_t k = 0; k < newRep[sh].size(); k++) {
                const uint32_t rep = newRep[sh][k];
                const std::vector<uint32_t>& v = young[rep];
                const auto sid = static_cast<uint32_t>(sid0 + sidBase[sh] + k);
                FrozenSet& st = sets[sid];
                st.off = off;
                st.size = static_cast<uint32_t>(v.size());
                st.fp = youngFp[rep];
                std::copy(v.begin(), v.end(), arena.begin() + off);
                off += v.size();
                internAdd[sh].emplace_back(setlayout::mix64(st.fp), sid);
                if (needReverse) {
                    for (uint32_t e : v) revAdd[sh][e % T].emplace_back(e, sid);
                }
                a.created++;
            }
            for (std::size_t j = shOff[sh]; j < shOff[sh + 1]; j++) {
                const uint32_t s = flat[j];
                uint32_t sid = tgt[j];
                if (sid >= NONE - 1 - newRep[sh].size() && sid != NONE) {
                    sid = static_cast<uint32_t>(sid0 + sidBase[sh] + (NONE - 1 - sid));
                } else {
                    a.hits++;
                    if (sets[sid].refs == 0) a.revived += sets[sid].size;  // a dead set comes back
                }
                tgt[j] = sid;
                FrozenSet& st = sets[sid];
                st.refs++;
                const std::size_t sz = young[s].size();
                if (needReverse) {
                    st.keys.push_back(s);
                    a.stale += sz;
                }
                a.entries += sz;
            }
        }
        // the young sets of the promoted slots are dropped in parallel over the slots (a shard can
        // hold most of them)
#pragma omp parallel for schedule(dynamic, 1024) num_threads(nt)
        for (std::size_t j = 0; j < N; j++) {
            const uint32_t s = flat[j];
            keyState[s] = tgt[j];
            std::vector<uint32_t>().swap(young[s]);
            youngFp[s] = 0;
        }
        // the hits above are counted per slot that reused an existing set; new-set slots other
        // than the representative are hits on the set created in this pass (as promote() counts)
        for (std::size_t sh = 0; sh < S; sh++) {
            const Acc& a = acc[sh];
            const std::size_t cnt = shOff[sh + 1] - shOff[sh];
            stats.setsCreated += a.created;
            stats.internHits += a.hits + (cnt - a.hits - a.created);
            stats.promotions += cnt;
            deadEntries -= a.revived;
            staleYoung += a.stale;
            youngEntries -= a.entries;
        }
        intern.bulkInsert(internAdd, [&](uint32_t id) { return setlayout::mix64(sets[id].fp); }, T);
        if (needReverse) {
            runParallel(T, [&](std::size_t owner) {
                for (std::size_t sh = 0; sh < S; sh++) {
                    for (auto [e, sid] : revAdd[sh][owner]) revOld[e].push_back(sid);
                }
            });
        }
    }

    void promote(uint32_t s) {
        std::vector<uint32_t>& v = young[s];
        const uint64_t fp = youngFp[s];
        const uint64_t h = setlayout::mix64(fp);
        uint32_t sid = intern.find(h, [&](uint32_t id) {
            return sets[id].fp == fp && sets[id].size == v.size() &&
                   std::equal(v.begin(), v.end(), arena.begin() + sets[id].off);
        });
        if (sid == NONE) {
            sid = static_cast<uint32_t>(sets.size());
            sets.emplace_back();
            FrozenSet& st = sets.back();
            st.off = arena.size();
            st.size = static_cast<uint32_t>(v.size());
            arena.insert(arena.end(), v.begin(), v.end());
            st.fp = fp;
            intern.insert(h, sid, [&](uint32_t id) { return setlayout::mix64(sets[id].fp); });
            if (needReverse) {
                for (uint32_t e : v) revOld[e].push_back(sid);
            }
            stats.setsCreated++;
        } else {
            stats.internHits++;
            if (sets[sid].refs == 0) deadEntries -= sets[sid].size;  // a dead set comes back
        }
        FrozenSet& st = sets[sid];
        st.refs++;
        if (needReverse) {
            st.keys.push_back(s);
            staleYoung += v.size();
        }
        keyState[s] = sid;
        youngEntries -= v.size();
        std::vector<uint32_t>().swap(v);
        youngFp[s] = 0;
        stats.promotions++;
    }

    std::string name;
    std::vector<std::size_t> keyCols;
    std::vector<std::size_t> payCols;
    std::vector<RouteInfo> routes;
    bool needReverse = false;

    RowStore keys;
    RowStore elems;

    // per key slot
    std::vector<uint32_t> keyState;            // frozen set id, or YOUNG
    std::vector<std::vector<uint32_t>> young;  // young set (sorted), empty for old keys
    std::vector<uint64_t> youngFp;             // fingerprint of the young set
    std::vector<uint32_t> lastChange;          // round of the last change
    std::vector<uint32_t> youngSlots;          // the young keys
    std::vector<uint32_t> base;                // young key: frozen set it was demoted from (its other elements), or NONE

    // frozen sets
    std::vector<FrozenSet> sets;
    std::vector<uint32_t> arena;  // elements of all frozen sets, one allocation
    IdTable intern;  // by fingerprint

    // reverse index (needReverse only)
    std::vector<std::vector<uint32_t>> revOld;    // element -> frozen sets containing it
    /** A young reverse entry: valid while key `s` is young in generation `gen` (else stale). */
    struct YRef {
        uint32_t s;
        uint32_t gen;
    };
    std::vector<std::vector<YRef>> revYoung;  // element -> young keys containing it (lazy deletion)
    std::vector<uint32_t> youngGen;           // per key slot: bumped each time the key becomes young again
    std::size_t staleYoung = 0;               // stale entries in revYoung
    std::size_t staleMin = 65536;             // compaction slack (setStaleMin, for tests)
    std::size_t staleDiv = 8;                 // compact when stale > live / staleDiv + staleMin (env SOUFFLE_SETLAYOUT_STALE_DIV)
    std::vector<uint32_t> elemIds;                // elemIds[e] == e: element spans for reverse searches

    std::size_t numTuples = 0;
    std::size_t deadEntries = 0;  // arena entries of dead, not yet freed sets
    std::size_t youngEntries = 0;
    std::size_t round = 0;
    std::size_t age = 8;
    std::size_t parMin = 4096;
    // fewest new-key/element misses (mergeFrom step 2) and promotions (gc) handled in parallel
    // (env SOUFFLE_SETLAYOUT_BULK_MIN, default 65536; 0: always serial)
    std::size_t bulkNewMin = 65536;
    bool timesOn = false;
    std::string verdictPath;      // SOUFFLE_SETLAYOUT_VERDICT: append sample and final verdicts here
    std::size_t sampleRound = 32;  // SOUFFLE_SETLAYOUT_SAMPLE_ROUND
    bool finalWritten = false;
    double minRatio = 2.0;         // SOUFFLE_SETLAYOUT_MIN_RATIO: confirm if tuples / stored >= this

    /**
     * Does the layout pay? Distinct sets are counted by fingerprint over all keys (young and
     * frozen); stored = keys + entries of the distinct sets. Appends one line to verdictPath.
     */
    void writeVerdict(const char* kind) const {
        std::vector<std::pair<uint64_t, uint32_t>> fps;
        fps.reserve(keys.rows());
        for (uint32_t s = 0; s < keys.rows(); s++) {
            fps.emplace_back(slotFingerprint(s), static_cast<uint32_t>(slotSize(s)));
        }
        std::sort(fps.begin(), fps.end());
        std::size_t distinct = 0;
        std::size_t entries = 0;
        for (std::size_t i = 0; i < fps.size(); i++) {
            if (i == 0 || fps[i].first != fps[i - 1].first) {
                distinct++;
                entries += fps[i].second;
            }
        }
        const double stored = static_cast<double>(keys.rows() + entries);
        const double ratio = stored > 0 ? static_cast<double>(numTuples) / stored : 0.0;
        if (FILE* f = std::fopen(verdictPath.c_str(), "a")) {
            std::fprintf(f,
                    "setlayout-verdict %s %s %s round %zu tuples %zu keys %zu distinct_sets %zu set_entries %zu "
                    "ratio %.2f\n",
                    name.c_str(), ratio >= minRatio ? "confirm" : "reject", kind, round, numTuples, keys.rows(),
                    distinct, entries, ratio);
            std::fclose(f);
        }
    }
    double times[8] = {0, 0, 0, 0, 0, 0, 0, 0};  // seconds per phase of mergeFrom and gc
    double roundTimes0[8] = {0, 0, 0, 0, 0, 0, 0, 0};  // times[] at the start of the current mergeFrom
    bool fillMode = false;              // fillFrozen() is running
    std::size_t countMin = 65536;       // fewest pairs per owner merged by counting sort (setCountMin)
    std::size_t missCap = 1u << 20;     // misses kept per thread before the rescan path (SOUFFLE_SETLAYOUT_MISS_CAP)
    std::size_t roundIn = 0, roundFresh = 0, roundDem = 0;  // last mergeFrom: input, new tuples, demotions (TIMES log)
    double roundMin = 0.5;  // SOUFFLE_SETLAYOUT_ROUND_MIN: smallest round printed with SOUFFLE_SETLAYOUT_TIMES
    std::chrono::steady_clock::time_point tick0;
    void tick() {
        if (timesOn) tick0 = std::chrono::steady_clock::now();
    }
    void tock(int phase) {
        if (timesOn) {
            auto now = std::chrono::steady_clock::now();
            times[phase] += std::chrono::duration<double>(now - tick0).count();
            tick0 = now;
        }
    }
    Policy policy = Policy::Fixed;
    std::vector<uint8_t> demotes;  // per key slot: demotions so far (saturating)
    bool gcOn = true;
    bool logOn = false;
    setlayout::Stats stats;
    mutable setlayout::Stats lastLogged;
    std::mutex writeMutex;
};

}  // namespace souffle
