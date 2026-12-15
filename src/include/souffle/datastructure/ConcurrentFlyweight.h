/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2021, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */
#pragma once

#include "ConcurrentInsertOnlyHashMap.h"
#include "souffle/utility/ParallelUtil.h"
#include <array>
#include <atomic>
#include <cassert>
#include <cstring>
#include <mutex>

namespace souffle {

/**
 * A concurrent, almost lock-free associative datastructure that implements the
 * Flyweight pattern.  Assigns a unique index to each inserted key. Elements
 * cannot be removed, the datastructure can only grow.
 *
 * The datastructure enables a configurable number of concurrent access lanes.
 * Access to the datastructure is lock-free between different lanes.
 * Concurrent accesses through the same lane is sequential.
 *
 * Growing the hash-map requires to temporarily lock all lanes to let a
 * single lane perform the growing operation. The global lock is amortized
 * thanks to an exponential growth strategy.
 *
 * The index -> key direction (fetch) takes no lock: the index array is an
 * append-only list of chunks that never move once allocated, and each slot is
 * published with a release store and read with an acquire load.
 *
 */
template <class LanesPolicy, class Key, class Hash = std::hash<Key>, class KeyEqual = std::equal_to<Key>,
        class KeyFactory = details::Factory<Key>>
class ConcurrentFlyweight {
public:
    using lane_id = typename LanesPolicy::lane_id;
    using index_type = std::size_t;
    using key_type = Key;
    using value_type = std::pair<const Key, const index_type>;
    using pointer = const value_type*;
    using reference = const value_type&;

private:
    // Effectively:
    //  data slot_type = NONE | END | Idx index_type
    //  The last two values in the domain of `index_type` are used to represent cases `NONE` and `END`
    // TODO: strong type-def wrap this to prevent implicit conversions
    using slot_type = index_type;
    static constexpr slot_type NONE = std::numeric_limits<slot_type>::max();  // special case: `std::nullopt`
    static constexpr slot_type END = NONE - 1;                                // special case: end iterator
    static constexpr slot_type SLOT_MAX = END;  // +1 the largest non-special slot value

    static_assert(std::is_same_v<slot_type, index_type>,
            "conversion helpers assume they're the underlying type, "
            "with the last two values reserved for special cases");
    static_assert(std::is_unsigned_v<slot_type>);

    /// Converts from index to slot.
    static slot_type slot(const index_type I) {
        // not expected to happen. you'll run out of memory long before.
        assert(I < SLOT_MAX && "can't represent index in `slot_type` domain");
        return static_cast<slot_type>(I);
    }

    /// Converts from slot to index.
    static index_type index(const slot_type S) {
        assert(S < SLOT_MAX && "slot is sentinal value; can't convert to index !!");
        return static_cast<index_type>(S);
    }

public:
    /// Iterator with concurrent access to the datastructure.
    struct Iterator {
        using iterator_category = std::input_iterator_tag;
        using value_type = ConcurrentFlyweight::value_type;
        using pointer = ConcurrentFlyweight::pointer;
        using reference = ConcurrentFlyweight::reference;

    private:
        const ConcurrentFlyweight* This;

        /// Access lane to the datastructure.
        lane_id Lane;

        /// Current slot.
        slot_type Slot;

        /// Next slot that might be unassigned.
        slot_type NextMaybeUnassignedSlot;

        /// Handle that owns the next slot that might be unassigned.
        slot_type NextMaybeUnassignedHandle = NONE;

    public:
        // The 'begin' iterator
        Iterator(const ConcurrentFlyweight* This, const lane_id H)
                : This(This), Lane(H), Slot(NONE), NextMaybeUnassignedSlot(0) {
            FindNextMaybeUnassignedSlot();
            MoveToNextAssignedSlot();
        }

        // The 'end' iterator
        Iterator(const ConcurrentFlyweight* This)
                : This(This), Lane(0), Slot(END), NextMaybeUnassignedSlot(END) {}

        // The iterator starting at slot I, using access lane H.
        Iterator(const ConcurrentFlyweight* This, const lane_id H, const index_type I)
                : This(This), Lane(H), Slot(slot(I)), NextMaybeUnassignedSlot(slot(I)) {
            FindNextMaybeUnassignedSlot();
            MoveToNextAssignedSlot();
        }

        Iterator(const Iterator& That)
                : This(That.This), Lane(That.Lane), Slot(That.Slot),
                  NextMaybeUnassignedSlot(That.NextMaybeUnassignedSlot),
                  NextMaybeUnassignedHandle(That.NextMaybeUnassignedHandle) {}

        Iterator(Iterator&& That)
                : This(That.This), Lane(That.Lane), Slot(That.Slot),
                  NextMaybeUnassignedSlot(That.NextMaybeUnassignedSlot),
                  NextMaybeUnassignedHandle(That.NextMaybeUnassignedHandle) {}

        Iterator& operator=(const Iterator& That) {
            This = That.This;
            Lane = That.Lane;
            Slot = That.Slot;
            NextMaybeUnassignedSlot = That.NextMaybeUnassignedSlot;
            NextMaybeUnassignedHandle = That.NextMaybeUnassignedHandle;
        }

        Iterator& operator=(Iterator&& That) {
            This = That.This;
            Lane = That.Lane;
            Slot = That.Slot;
            NextMaybeUnassignedSlot = That.NextMaybeUnassignedSlot;
            NextMaybeUnassignedHandle = That.NextMaybeUnassignedHandle;
        }

        reference operator*() const {
            const auto Guard = This->Lanes.guard(Lane);
            return *This->loadSlot(index(Slot));
        }

        pointer operator->() const {
            const auto Guard = This->Lanes.guard(Lane);
            return This->loadSlot(index(Slot));
        }

        Iterator& operator++() {
            MoveToNextAssignedSlot();
            return *this;
        }

        Iterator operator++(int) {
            Iterator Tmp = *this;
            ++(*this);
            return Tmp;
        }

        bool operator==(const Iterator& That) const {
            return (This == That.This) && (Slot == That.Slot);
        }

        bool operator!=(const Iterator& That) const {
            return (This != That.This) || (Slot != That.Slot);
        }

    private:
        /** Find next slot after Slot that is maybe unassigned. */
        void FindNextMaybeUnassignedSlot() {
            NextMaybeUnassignedSlot = END;
            for (lane_id I = 0; I < This->Lanes.lanes(); ++I) {
                const auto Lane = This->Lanes.guard(I);
                if ((Slot == NONE || This->Handles[I].NextSlot > Slot) &&
                        This->Handles[I].NextSlot < NextMaybeUnassignedSlot) {
                    NextMaybeUnassignedSlot = This->Handles[I].NextSlot;
                    NextMaybeUnassignedHandle = I;
                }
            }
            if (NextMaybeUnassignedSlot == END) {
                NextMaybeUnassignedSlot = This->NextSlot.load(std::memory_order_acquire);
                NextMaybeUnassignedHandle = NONE;
            }
        }

        /**
         * Move Slot to next assigned slot and return true.
         * Otherwise the end is reached and Slot is assigned `END` and return false.
         */
        bool MoveToNextAssignedSlot() {
            static_assert(NONE == std::numeric_limits<slot_type>::max(),
                    "required for wrap around to 0 for begin-iterator-scan");
            static_assert(NONE + 1 == 0, "required for wrap around to 0 for begin-iterator-scan");

            while (Slot != END) {
                assert(Slot + 1 < SLOT_MAX);

                if (Slot + 1 < NextMaybeUnassignedSlot) {  // next unassigned slot not reached
                    Slot = Slot + 1;
                    if (Slot == 0 && This->FirstSlotIsReserved) {
                        continue;
                    }
                    return true;
                }

                if (NextMaybeUnassignedHandle == NONE) {  // reaching end
                    Slot = END;
                    NextMaybeUnassignedSlot = END;
                    NextMaybeUnassignedHandle = NONE;
                    return false;
                }

                if (NextMaybeUnassignedHandle != NONE) {  // maybe reaching the next unassigned slot
                    This->Lanes.lock(NextMaybeUnassignedHandle);
                    const bool IsAssigned = (Slot + 1 < This->Handles[NextMaybeUnassignedHandle].NextSlot);
                    This->Lanes.unlock(NextMaybeUnassignedHandle);
                    Slot = Slot + 1;
                    FindNextMaybeUnassignedSlot();
                    if (IsAssigned) {
                        return true;
                    }
                }
            }
            return false;
        }
    };

    using iterator = Iterator;

    /// Initialize the datastructure with the given capacity.
    ConcurrentFlyweight(const std::size_t LaneCount, const std::size_t InitialCapacity,
            const bool ReserveFirst, const Hash& hash = Hash(), const KeyEqual& key_equal = KeyEqual(),
            const KeyFactory& key_factory = KeyFactory())
            : Lanes(LaneCount), HandleCount(LaneCount),
              Mapping(LaneCount, InitialCapacity, hash, key_equal, key_factory),
              FirstSlotIsReserved(ReserveFirst) {
        Handles = std::make_unique<Handle[]>(HandleCount);
        NextSlot = (FirstSlotIsReserved ? 1 : 0);
        ensureSlots(InitialCapacity);
    }

    /// Initialize the datastructure with a capacity of 8 elements.
    ConcurrentFlyweight(const std::size_t LaneCount, const bool ReserveFirst, const Hash& hash = Hash(),
            const KeyEqual& key_equal = KeyEqual(), const KeyFactory& key_factory = KeyFactory())

            : ConcurrentFlyweight(LaneCount, 8, ReserveFirst, hash, key_equal, key_factory) {}

    /// Initialize the datastructure with a capacity of 8 elements.
    ConcurrentFlyweight(const std::size_t LaneCount, const Hash& hash = Hash(),
            const KeyEqual& key_equal = KeyEqual(), const KeyFactory& key_factory = KeyFactory())
            : ConcurrentFlyweight(LaneCount, 8, false, hash, key_equal, key_factory) {}

    virtual ~ConcurrentFlyweight() {
        for (lane_id I = 0; I < HandleCount; ++I) {
            if (Handles[I].NextNode) {
                delete Handles[I].NextNode;
            }
        }
        for (auto& Chunk : Chunks) {
            delete[] Chunk.load(std::memory_order_relaxed);
        }
    }

    /**
     * Change the number of lanes and possibly grow the number of handles.
     * Do not use while threads are using this datastructure.
     */
    void setNumLanes(const std::size_t NumLanes) {
        if (NumLanes > HandleCount) {
            std::unique_ptr<Handle[]> NextHandles = std::make_unique<Handle[]>(NumLanes);
            std::copy(Handles.get(), Handles.get() + HandleCount, NextHandles.get());
            Handles.swap(NextHandles);
            HandleCount = NumLanes;
        }
        Mapping.setNumLanes(NumLanes);
        Lanes.setNumLanes(NumLanes);
    }

    /**
     * Make room for at least the given number of elements without growing.
     * Do not use while threads are using this datastructure.
     */
    void reserve(const std::size_t Count) {
        Mapping.reserve(Count);
        ensureSlots(Count);
    }

    /**
     * Reserve `Count` consecutive indices for insertAt() and return the first one.
     * Do not use while threads are using this datastructure.
     */
    index_type reserveIndices(const std::size_t Count) {
        const slot_type First = NextSlot.load();
        reserve(static_cast<std::size_t>(First) + Count);
        NextSlot = First + Count;
        return static_cast<index_type>(First);
    }

    /**
     * Insert a key that is not in the datastructure at an index from reserveIndices().
     * Concurrent calls must use different keys and indices.
     */
    template <class... Args>
    void insertAt(const lane_id H, const index_type Idx, Args&&... Xs) {
        const auto Lane = Lanes.guard(H);
        node_type Node = Mapping.node(Idx);
        ensureSlots(static_cast<std::size_t>(Idx) + 1);
        storeSlot(Idx, &Node->value());
        auto Res = Mapping.get(H, Node, std::forward<Args>(Xs)...);
        if (!Res.second) {
            // already present (callers prevent this): leave the index unused
            storeSlot(Idx, nullptr);
            delete Node;
        }
    }

    /** Return a concurrent iterator on the first element. */
    /**
     * insertAt() of a key whose hash the caller computed (Hash()(key)), without a shared
     * counter update per key: for bulk inserts into room made by reserveIndices(). Call
     * addInserted() with the number of keys inserted when all inserts are done.
     * @return true if inserted (false: the key was already mapped; nothing changed).
     */
    template <class... Args>
    bool insertAtHashed(const lane_id H, const index_type Idx, const std::size_t HashValue, Args&&... Xs) {
        const auto Lane = Lanes.guard(H);
        node_type Node = Mapping.node(Idx);
        ensureSlots(static_cast<std::size_t>(Idx) + 1);
        storeSlot(Idx, &Node->value());
        if (!Mapping.insertReservedHashed(H, Node, HashValue, std::forward<Args>(Xs)...)) {
            storeSlot(Idx, nullptr);
            delete Node;
            return false;
        }
        return true;
    }

    /** Count keys inserted by insertAtHashed(). Not concurrent with other operations. */
    void addInserted(const std::size_t Count) {
        Mapping.addSize(Count);
    }

    /** weakContains() with the key's hash computed by the caller (Hash()(X)). */
    template <typename K>
    bool weakContainsHashed(const lane_id H, const std::size_t HashValue, const K& X) const {
        return Mapping.weakFindHashed(H, HashValue, X) != nullptr;
    }

    Iterator begin(const lane_id H) const {
        return Iterator(this, H);
    }

    /** Return an iterator past the last element. */
    Iterator end() const {
        return Iterator(this);
    }

    /// Return true if the value is in the map.
    template <typename K>
    bool weakContains(const lane_id H, const K& X) const {
        return Mapping.weakContains(H, X);
    }

    /// Return the value associated with the given index.
    /// Assumption: the index is mapped in the datastructure.
    /// Takes no lock (see the class comment); the lane is not used.
    const Key& fetch(const lane_id, const index_type Idx) const {
        return fetch(Idx);
    }

    /// Return the value associated with the given index, without taking any lock.
    /// Assumption: the index is mapped in the datastructure.
    const Key& fetch(const index_type Idx) const {
        const value_type* V = loadSlot(Idx);
        assert(V != nullptr && "fetch of an index that is not mapped");
        return V->first;
    }

    /// Return the pair of the index for the given value and a boolean
    /// indicating if the value was already present (false) or inserted by this handle (true).
    /// Insert the value and return a fresh index if the value is not
    /// yet indexed.
    template <class... Args>
    std::pair<index_type, bool> findOrInsert(const lane_id H, Args&&... Xs) {
        if constexpr (sizeof...(Args) == 1) {
            // Fast path for keys that are already present (the common case when
            // loading facts): a plain lookup does not write to shared memory. The
            // insertion path below writes the lane's reserved slot before the
            // lookup, and the reserved slots of different lanes are adjacent in
            // `Slots`, so concurrent lookups through that path keep invalidating
            // each other's cache lines. The lookup does not touch `Slots`, so it
            // only needs the map's lane (taken by weakFind), not this one.
            if (const auto* Found = Mapping.weakFind(H, Xs...)) {
                return std::make_pair(Found->second, false);
            }
        }

        const auto Lane = Lanes.guard(H);
        node_type Node;

        slot_type Slot = Handles[H].NextSlot;

        if (Slot == NONE) {
            // Reserve a slot for the lane and make sure its memory location
            // exists. Allocating a chunk does not move the existing ones, so
            // it needs no lane lock and concurrent fetches are not disturbed.
            Slot = NextSlot++;
            ensureSlots(static_cast<std::size_t>(Slot) + 1);
            Handles[H].NextSlot = Slot;
            Handles[H].NextNode = Mapping.node(static_cast<index_type>(Slot));
        }

        Node = Handles[H].NextNode;

        // Insert key in the index in advance. The release store makes the
        // node's value visible to any thread that later reads the slot.
        storeSlot(index(Slot), &Node->value());

        auto Res = Mapping.get(H, Node, std::forward<Args>(Xs)...);
        if (Res.second) {
            // Inserted by self, slot is consumed, clear the lane's state.
            Handles[H].clear();
            return std::make_pair(static_cast<index_type>(Slot), true);
        } else {
            // Inserted concurrently by another thread, clearing the slot is
            // not strictly needed but it avoids leaving a dangling pointer
            // there.
            //
            // The reserved slot and node remains in the lane state so that
            // they can be consumed by the next insertion operation on this
            // lane.
            storeSlot(index(Slot), nullptr);
            return std::make_pair(Res.first->second, false);
        }
    }

private:
    using map_type = ConcurrentInsertOnlyHashMap<LanesPolicy, Key, index_type, Hash, KeyEqual, KeyFactory>;
    using node_type = typename map_type::node_type;

    struct Handle {
        void clear() {
            NextSlot = NONE;
            NextNode = nullptr;
        }

        slot_type NextSlot = NONE;
        node_type NextNode = nullptr;
    };

protected:
    // The concurrency manager.
    LanesPolicy Lanes;

private:
    // Number of handles
    std::size_t HandleCount;

    // Handle for each concurrent lane.
    std::unique_ptr<Handle[]> Handles;

    // The slot of index I points to the value associated with index I.
    //
    // Slots live in an append-only list of chunks: chunk K holds
    // (FirstChunkSize << K) slots and covers the indices
    // [FirstChunkSize * (2^K - 1), FirstChunkSize * (2^(K+1) - 1)).
    // A chunk never moves once allocated, so readers need no lock; the total
    // allocated size stays below twice the number of slots in use (plus the
    // first chunk), as with a doubling array, and growing copies nothing.
    using slot_cell = std::atomic<const value_type*>;
    static constexpr unsigned FirstChunkLog = 6;
    static constexpr std::size_t FirstChunkSize = std::size_t(1) << FirstChunkLog;
    static constexpr std::size_t MaxChunks = sizeof(std::size_t) * 8 - FirstChunkLog;
    std::array<std::atomic<slot_cell*>, MaxChunks> Chunks{};

    // Serializes chunk allocation (rare: once per chunk).
    std::mutex ChunkAllocation;

    // The map from keys to index.
    map_type Mapping;

    // Next available slot.
    std::atomic<slot_type> NextSlot;


    /// If true, the first slot (index 0) is not a valid entry.
    const bool FirstSlotIsReserved;

    /// Return the chunk number of the given index and the position inside the chunk.
    static std::pair<std::size_t, std::size_t> locate(const std::size_t Idx) {
        const std::size_t P = Idx + FirstChunkSize;
        const std::size_t Log = floorLog2(P);
        const std::size_t K = Log - FirstChunkLog;
        return {K, P - (std::size_t(1) << Log)};
    }

    static std::size_t floorLog2(const std::size_t X) {
        assert(X != 0);
#if defined(__GNUC__) || defined(__clang__)
        return sizeof(unsigned long long) * 8 - 1 - static_cast<std::size_t>(__builtin_clzll(X));
#else
        std::size_t L = 0;
        for (std::size_t Y = X; Y > 1; Y >>= 1) {
            ++L;
        }
        return L;
#endif
    }

    /// Make sure the slots of indices [0, Count) exist. Thread-safe.
    void ensureSlots(const std::size_t Count) {
        if (Count == 0) {
            return;
        }
        const std::size_t Last = locate(Count - 1).first;
        if (Chunks[Last].load(std::memory_order_acquire) != nullptr) {
            // chunks are allocated in order, so all earlier ones exist too
            return;
        }
        std::lock_guard<std::mutex> Guard(ChunkAllocation);
        for (std::size_t K = 0; K <= Last; ++K) {
            if (Chunks[K].load(std::memory_order_relaxed) == nullptr) {
                // value-initialized: every slot starts as nullptr
                slot_cell* Chunk = new slot_cell[FirstChunkSize << K]();
                Chunks[K].store(Chunk, std::memory_order_release);
            }
        }
    }

    /// Publish the value of a slot whose chunk exists.
    void storeSlot(const index_type Idx, const value_type* V) {
        const auto [K, Off] = locate(static_cast<std::size_t>(Idx));
        slot_cell* Chunk = Chunks[K].load(std::memory_order_acquire);
        assert(Chunk != nullptr && "slot chunk not allocated");
        Chunk[Off].store(V, std::memory_order_release);
    }

    /// Read the value of a slot; nullptr if the slot is unset or its chunk does not exist.
    const value_type* loadSlot(const index_type Idx) const {
        const auto [K, Off] = locate(static_cast<std::size_t>(Idx));
        assert(K < MaxChunks);
        const slot_cell* Chunk = Chunks[K].load(std::memory_order_acquire);
        if (Chunk == nullptr) {
            return nullptr;
        }
        return Chunk[Off].load(std::memory_order_acquire);
    }
};

#ifdef _OPENMP
/** A Flyweight datastructure with concurrent access specialized for OpenMP. */
template <class Key, class Hash = std::hash<Key>, class KeyEqual = std::equal_to<Key>,
        class KeyFactory = details::Factory<Key>>
class OmpFlyweight : protected ConcurrentFlyweight<ConcurrentLanes, Key, Hash, KeyEqual, KeyFactory> {
public:
    using Base = ConcurrentFlyweight<ConcurrentLanes, Key, Hash, KeyEqual, KeyFactory>;
    using index_type = typename Base::index_type;
    using lane_id = typename Base::lane_id;
    using iterator = typename Base::iterator;

    explicit OmpFlyweight(const std::size_t LaneCount, const std::size_t InitialCapacity = 8,
            const bool ReserveFirst = false, const Hash& hash = Hash(),
            const KeyEqual& key_equal = KeyEqual(), const KeyFactory& key_factory = KeyFactory())
            : Base(LaneCount, InitialCapacity, ReserveFirst, hash, key_equal, key_factory) {}

    iterator begin() const {
        return Base::begin(Base::Lanes.threadLane());
    }

    using Base::reserve;
    using Base::reserveIndices;

    template <class... Args>
    void insertAt(const index_type Idx, Args&&... Xs) {
        Base::insertAt(Base::Lanes.threadLane(), Idx, std::forward<Args>(Xs)...);
    }

    template <class... Args>
    bool insertAtHashed(const index_type Idx, const std::size_t HashValue, Args&&... Xs) {
        return Base::insertAtHashed(Base::Lanes.threadLane(), Idx, HashValue, std::forward<Args>(Xs)...);
    }

    using Base::addInserted;

    template <typename K>
    bool weakContainsHashed(const std::size_t HashValue, const K& X) const {
        return Base::weakContainsHashed(Base::Lanes.threadLane(), HashValue, X);
    }

    iterator end() const {
        return Base::end();
    }

    template <typename K>
    bool weakContains(const K& X) const {
        return Base::weakContains(Base::Lanes.threadLane(), X);
    }

    const Key& fetch(const index_type Idx) const {
        return Base::fetch(Idx);
    }

    template <class... Args>
    std::pair<index_type, bool> findOrInsert(Args&&... Xs) {
        return Base::findOrInsert(Base::Lanes.threadLane(), std::forward<Args>(Xs)...);
    }
};
#endif

/**
 * A Flyweight datastructure with sequential access.
 *
 * Reuse the concurrent flyweight with a single access handle.
 */
template <class Key, class Hash = std::hash<Key>, class KeyEqual = std::equal_to<Key>,
        class KeyFactory = details::Factory<Key>>
class SeqFlyweight : protected ConcurrentFlyweight<SeqConcurrentLanes, Key, Hash, KeyEqual, KeyFactory> {
public:
    using Base = ConcurrentFlyweight<SeqConcurrentLanes, Key, Hash, KeyEqual, KeyFactory>;
    using index_type = typename Base::index_type;
    using lane_id = typename Base::lane_id;
    using iterator = typename Base::iterator;

    explicit SeqFlyweight(const std::size_t NumLanes, const std::size_t InitialCapacity = 8,
            const bool ReserveFirst = false, const Hash& hash = Hash(),
            const KeyEqual& key_equal = KeyEqual(), const KeyFactory& key_factory = KeyFactory())
            : Base(NumLanes, InitialCapacity, ReserveFirst, hash, key_equal, key_factory) {}

    iterator begin() const {
        return Base::begin(0);
    }

    using Base::reserve;
    using Base::reserveIndices;

    template <class... Args>
    void insertAt(const index_type Idx, Args&&... Xs) {
        Base::insertAt(0, Idx, std::forward<Args>(Xs)...);
    }

    template <class... Args>
    bool insertAtHashed(const index_type Idx, const std::size_t HashValue, Args&&... Xs) {
        return Base::insertAtHashed(0, Idx, HashValue, std::forward<Args>(Xs)...);
    }

    using Base::addInserted;

    template <typename K>
    bool weakContainsHashed(const std::size_t HashValue, const K& X) const {
        return Base::weakContainsHashed(0, HashValue, X);
    }

    iterator end() const {
        return Base::end();
    }

    template <typename K>
    bool weakContains(const K& X) const {
        return Base::weakContains(0, X);
    }

    const Key& fetch(const index_type Idx) const {
        return Base::fetch(Idx);
    }

    template <class... Args>
    std::pair<index_type, bool> findOrInsert(Args&&... Xs) {
        return Base::findOrInsert(0, std::forward<Args>(Xs)...);
    }
};

#ifdef _OPENMP
template <class Key, class Hash = std::hash<Key>, class KeyEqual = std::equal_to<Key>,
        class KeyFactory = details::Factory<Key>>
using FlyweightImpl = OmpFlyweight<Key, Hash, KeyEqual, KeyFactory>;
#else
template <class Key, class Hash = std::hash<Key>, class KeyEqual = std::equal_to<Key>,
        class KeyFactory = details::Factory<Key>>
using FlyweightImpl = SeqFlyweight<Key, Hash, KeyEqual, KeyFactory>;
#endif

}  // namespace souffle
