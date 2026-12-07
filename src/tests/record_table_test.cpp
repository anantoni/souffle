/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2020, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file record_table_test.cpp
 *
 * Tests the record table.
 *
 ***********************************************************************/

#include "tests/test.h"

#include "souffle/RamTypes.h"
#include "souffle/RecordTable.h"
#include "souffle/datastructure/RecordTableImpl.h"
#include <algorithm>
#include <atomic>
#include <functional>
#include <iostream>
#include <limits>
#include <random>
#include <string>
#include <vector>

#include <cstddef>
#include <cstdlib>

#ifdef _OPENMP
#include <omp.h>
#endif

namespace souffle::test {

#define NUMBER_OF_TESTS 100

TEST(Pack, Tuple) {
    SpecializedRecordTable<3> recordTable;
    const Tuple<RamDomain, 3> tuple = {{1, 2, 3}};

    RamDomain ref = pack(recordTable, tuple);

    const RamDomain* ptr = recordTable.unpack(ref, 3);

    for (std::size_t i = 0; i < 3; ++i) {
        EXPECT_EQ(tuple[i], ptr[i]);
    }
}

TEST(Pack, InitList) {
    SpecializedRecordTable<3> recordTable;

    RamDomain ref = recordTable.pack({1, 2, 3});

    const RamDomain* ptr = recordTable.unpack(ref, 3);

    EXPECT_EQ(1, ptr[0]);
    EXPECT_EQ(2, ptr[1]);
    EXPECT_EQ(3, ptr[2]);
}

TEST(Pack, InitListHelper) {
    SpecializedRecordTable<3> recordTable;

    RamDomain ref = pack(recordTable, {1, 2, 3});

    const RamDomain* ptr = recordTable.unpack(ref, 3);

    EXPECT_EQ(1, ptr[0]);
    EXPECT_EQ(2, ptr[1]);
    EXPECT_EQ(3, ptr[2]);
}

TEST(Enumerate, Empty) {
    SpecializedRecordTable<2> recordTable;

    std::size_t count = 0;
    recordTable.enumerate([&](const RamDomain*, std::size_t, RamDomain) { count += 1; });
    EXPECT_EQ(0, count);
}

TEST(Enumerate, Three) {
    SpecializedRecordTable<3> recordTable;
    RamDomain ref = pack(recordTable, {1, 2, 3});

    recordTable.enumerate([&](const RamDomain* t, std::size_t arity, RamDomain idx) {
        EXPECT_EQ(3, arity);
        EXPECT_EQ(ref, idx);
        EXPECT_EQ(1, t[0]);
        EXPECT_EQ(2, t[1]);
        EXPECT_EQ(3, t[2]);
    });
}

// Generate random tuples
// pack them all
// unpack and test for equality
TEMPLATE_TEST(PackUnpack, Tuple, std::size_t TupleSize, TupleSize) {
    using tupleType = Tuple<RamDomain, TupleSize>;
    constexpr std::size_t tupleSize = TupleSize;

    SpecializedRecordTable<3> recordTable;

    // Setup random number generation
    std::default_random_engine randomGenerator(3);
    std::uniform_int_distribution<RamDomain> distribution(
            std::numeric_limits<RamDomain>::lowest(), std::numeric_limits<RamDomain>::max());

    auto random = std::bind(distribution, randomGenerator);
    auto rnd = [&]() { return random(); };

    // Tuples that will be packed
    std::vector<tupleType> toPack(NUMBER_OF_TESTS);

    // Tuple reference after they are packed.
    std::vector<RamDomain> tupleRef(NUMBER_OF_TESTS);

    // Generate and pack the tuples
    for (std::size_t i = 0; i < NUMBER_OF_TESTS; ++i) {
        std::generate(toPack[i].begin(), toPack[i].end(), rnd);
        tupleRef[i] = pack(recordTable, toPack[i]);
        EXPECT_LT(0, tupleRef[i]);
    }

    // unpack and test
    for (std::size_t i = 0; i < NUMBER_OF_TESTS; ++i) {
        const RamDomain* unpacked = recordTable.unpack(tupleRef[i], tupleSize);
        tupleType cmp;
        std::copy_n(unpacked, TupleSize, cmp.begin());
        EXPECT_EQ(toPack[i], cmp);
    }
}

INSTANTIATE_TEMPLATE_TEST(PackUnpack, Tuple, 0);
INSTANTIATE_TEMPLATE_TEST(PackUnpack, Tuple, 1);
INSTANTIATE_TEMPLATE_TEST(PackUnpack, Tuple, 2);
INSTANTIATE_TEMPLATE_TEST(PackUnpack, Tuple, 3);
INSTANTIATE_TEMPLATE_TEST(PackUnpack, Tuple, 4);
INSTANTIATE_TEMPLATE_TEST(PackUnpack, Tuple, 5);
INSTANTIATE_TEMPLATE_TEST(PackUnpack, Tuple, 6);
INSTANTIATE_TEMPLATE_TEST(PackUnpack, Tuple, 7);
INSTANTIATE_TEMPLATE_TEST(PackUnpack, Tuple, 11);
INSTANTIATE_TEMPLATE_TEST(PackUnpack, Tuple, 23);
INSTANTIATE_TEMPLATE_TEST(PackUnpack, Tuple, 59);

// Generate random vectors
// pack them all
// unpack and test for equality
TEMPLATE_TEST(PackUnpack, Vector, std::size_t VectorSize, VectorSize) {
    constexpr std::size_t vectorSize = VectorSize;

    // Setup random number generation
    std::default_random_engine randomGenerator(3);
    std::uniform_int_distribution<RamDomain> distribution(
            std::numeric_limits<RamDomain>::lowest(), std::numeric_limits<RamDomain>::max());

    auto random = std::bind(distribution, randomGenerator);
    auto rnd = [&]() { return random(); };

    SpecializedRecordTable<VectorSize> recordTable;

    // Tuples that will be packed
    std::vector<std::vector<RamDomain>> toPack(NUMBER_OF_TESTS);

    // Tuple reference after they are packed.
    std::vector<RamDomain> tupleRef(NUMBER_OF_TESTS);

    // Generate and pack the tuples
    for (std::size_t i = 0; i < NUMBER_OF_TESTS; ++i) {
        toPack[i].resize(vectorSize);
        std::generate(toPack[i].begin(), toPack[i].end(), rnd);
        tupleRef[i] = recordTable.pack(toPack[i].data(), vectorSize);
        EXPECT_LT(0, tupleRef[i]);
    }

    // unpack and test
    for (std::size_t i = 0; i < NUMBER_OF_TESTS; ++i) {
        const RamDomain* unpacked{recordTable.unpack(tupleRef[i], vectorSize)};
        for (std::size_t j = 0; j < vectorSize; ++j) {
            EXPECT_EQ(toPack[i][j], unpacked[j]);
        }
    }
}

// special version of the test for vector of size 0
SPECIALIZE_TEMPLATE_TEST(PackUnpack, Vector, 0) {
    SpecializedRecordTable<0> recordTable;

    std::vector<RamDomain> toPack(0);

    RamDomain tupleRef = recordTable.pack(toPack.data(), 0);

    // empty record has reference 1
    EXPECT_EQ(tupleRef, 1);
    const RamDomain* unpacked{recordTable.unpack(tupleRef, 0)};

    // unpacking empty record returns nullptr
    EXPECT_EQ(unpacked, nullptr);
}

INSTANTIATE_TEMPLATE_TEST(PackUnpack, Vector, 0);
INSTANTIATE_TEMPLATE_TEST(PackUnpack, Vector, 1);
INSTANTIATE_TEMPLATE_TEST(PackUnpack, Vector, 2);
INSTANTIATE_TEMPLATE_TEST(PackUnpack, Vector, 3);
INSTANTIATE_TEMPLATE_TEST(PackUnpack, Vector, 4);
INSTANTIATE_TEMPLATE_TEST(PackUnpack, Vector, 5);
INSTANTIATE_TEMPLATE_TEST(PackUnpack, Vector, 6);
INSTANTIATE_TEMPLATE_TEST(PackUnpack, Vector, 7);
INSTANTIATE_TEMPLATE_TEST(PackUnpack, Vector, 11);
INSTANTIATE_TEMPLATE_TEST(PackUnpack, Vector, 23);
INSTANTIATE_TEMPLATE_TEST(PackUnpack, Vector, 59);

// Concurrent pack and unpack: every thread packs the same records in its own
// order (so threads race to insert each record) and unpacks both its own
// references and references published by other threads while the table grows.
// Covers a specialized arity and a generic arity whose map is created
// concurrently. SOUFFLE_RECORD_STRESS_N overrides the number of records.
TEST(PackUnpack, ConcurrentStress) {
    std::size_t N = 200000;
    if (const char* E = std::getenv("SOUFFLE_RECORD_STRESS_N")) {
        N = static_cast<std::size_t>(std::strtoull(E, nullptr, 10));
    }
    constexpr std::size_t GenericArity = 5;
#ifdef _OPENMP
    const std::size_t Threads = static_cast<std::size_t>(std::max(4, omp_get_max_threads()));
#else
    const std::size_t Threads = 1;
#endif
    SpecializedRecordTable<2> recordTable;
    recordTable.setNumLanes(Threads);

    auto record2 = [](std::size_t K, RamDomain* R) {
        R[0] = static_cast<RamDomain>(K);
        R[1] = static_cast<RamDomain>(K * 7 + 1);
    };
    auto recordG = [](std::size_t K, RamDomain* R) {
        for (std::size_t I = 0; I < GenericArity; ++I) {
            R[I] = static_cast<RamDomain>(K * 13 + I);
        }
    };

    std::vector<std::atomic<RamDomain>> refs2(N);
    std::vector<std::atomic<RamDomain>> refsG(N);
    for (std::size_t I = 0; I < N; ++I) {
        refs2[I].store(0, std::memory_order_relaxed);
        refsG[I].store(0, std::memory_order_relaxed);
    }
    std::atomic<std::size_t> errors{0};
    std::atomic<std::size_t> crossUnpacks{0};

    auto check = [&](const RamDomain* Got, const RamDomain* Want, std::size_t Arity) {
        for (std::size_t I = 0; I < Arity; ++I) {
            if (Got[I] != Want[I]) {
                errors.fetch_add(1);
                return;
            }
        }
    };

    auto publish = [&](std::atomic<RamDomain>& Slot, RamDomain Ref) {
        RamDomain Expected = 0;
        if (!Slot.compare_exchange_strong(
                    Expected, Ref, std::memory_order_release, std::memory_order_acquire)) {
            if (Expected != Ref) {
                errors.fetch_add(1);  // two references for one record
            }
        }
    };

#pragma omp parallel num_threads(Threads)
    {
#ifdef _OPENMP
        const std::size_t T = static_cast<std::size_t>(omp_get_thread_num());
#else
        const std::size_t T = 0;
#endif
        std::default_random_engine rng(static_cast<unsigned>(T + 1));
        std::uniform_int_distribution<std::size_t> pick(0, N - 1);
        // each thread walks the keys from its own start with its own stride (coprime to N not needed)
        const std::size_t Start = (N / Threads) * T;
        std::size_t localCross = 0;
        RamDomain Want[GenericArity];
        for (std::size_t Step = 0; Step < N; ++Step) {
            const std::size_t K = (Start + Step) % N;
            const bool Generic = ((K + T) % 3 == 0);
            if (Generic) {
                recordG(K, Want);
                const RamDomain Ref = recordTable.pack(Want, GenericArity);
                publish(refsG[K], Ref);
                check(recordTable.unpack(Ref, GenericArity), Want, GenericArity);
            } else {
                record2(K, Want);
                const RamDomain Ref = recordTable.pack(Want, 2);
                publish(refs2[K], Ref);
                check(recordTable.unpack(Ref, 2), Want, 2);
            }
            // unpack a record that some other thread may have just packed
            const std::size_t J = pick(rng);
            if (const RamDomain Ref = refs2[J].load(std::memory_order_acquire)) {
                record2(J, Want);
                check(recordTable.unpack(Ref, 2), Want, 2);
                ++localCross;
            }
            if (const RamDomain Ref = refsG[J].load(std::memory_order_acquire)) {
                recordG(J, Want);
                check(recordTable.unpack(Ref, GenericArity), Want, GenericArity);
                ++localCross;
            }
        }
        crossUnpacks.fetch_add(localCross);
    }

    EXPECT_EQ(0, errors.load());
    EXPECT_LT(0, crossUnpacks.load());

    // every record packed exactly once per arity: references are distinct and enumerate sees each once
    std::vector<RamDomain> all2, allG;
    for (std::size_t I = 0; I < N; ++I) {
        if (refs2[I].load() != 0) all2.push_back(refs2[I].load());
        if (refsG[I].load() != 0) allG.push_back(refsG[I].load());
    }
    std::sort(all2.begin(), all2.end());
    std::sort(allG.begin(), allG.end());
    EXPECT_TRUE(std::adjacent_find(all2.begin(), all2.end()) == all2.end());
    EXPECT_TRUE(std::adjacent_find(allG.begin(), allG.end()) == allG.end());

    std::size_t count2 = 0, countG = 0;
    recordTable.enumerate([&](const RamDomain* t, std::size_t arity, RamDomain idx) {
        if (arity == 2) {
            ++count2;
            EXPECT_EQ(refs2[static_cast<std::size_t>(t[0])].load(), idx);
        } else if (arity == GenericArity) {
            ++countG;
            EXPECT_EQ(refsG[static_cast<std::size_t>(t[0]) / 13].load(), idx);
        }
    });
    EXPECT_EQ(all2.size(), count2);
    EXPECT_EQ(allG.size(), countG);
}

}  // namespace souffle::test
