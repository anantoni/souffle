# Souffle - A Datalog Compiler
# Copyright (c) 2026 The Souffle Developers. All rights reserved
# Licensed under the Universal Permissive License v 1.0 as shown at:
# - https://opensource.org/licenses/UPL
# - <souffle root>/licenses/SOUFFLE-UPL.txt

# Tests for IO=parquet (only built with SOUFFLE_USE_PARQUET=ON).
# Each case runs in interpreted and compiled (-c) mode.

set(PARQUET_TEST_CASES
    roundtrip_none_1000000
    roundtrip_snappy_1000000
    roundtrip_zstd_1000000
    roundtrip_zstd_7          # many small row groups
    large_none
    large_snappy
    large_zstd
    errors
    interop
    iodefault                 # --io-default / SOUFFLE_IO_DEFAULT*
    stream_1000000            # outputs of a fixpoint loop streamed to Parquet (compiled, 4 threads)
    stream_1000               # the same, many row groups
)

# Existing evaluation tests run once with CSV facts and once with the same facts as Parquet.
set(PARQUET_CSV_EQUIVALENCE_TESTS
    access1
    aggregates2
    independent_body1
    magic_circuit_sat
    magic_dfa
    magic_samegen
    sum-aggregate
)
foreach(EVAL_TEST ${PARQUET_CSV_EQUIVALENCE_TESTS})
    list(APPEND PARQUET_TEST_CASES csv_equivalence_${EVAL_TEST})
endforeach()

foreach(CASE ${PARQUET_TEST_CASES})
    foreach(MODE interpreted compiled)
        if (MODE STREQUAL "compiled")
            set(SUFFIX "_c")
        else()
            set(SUFFIX "")
        endif()
        set(TEST_NAME parquet/${CASE}${SUFFIX})
        add_test(NAME ${TEST_NAME}
            COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/run_parquet_test.py"
                --souffle $<TARGET_FILE:souffle>
                --mode ${MODE}
                --case ${CASE}
                --src "${CMAKE_CURRENT_SOURCE_DIR}"
                --evaluation "${PROJECT_SOURCE_DIR}/tests/evaluation"
                --work "${CMAKE_CURRENT_BINARY_DIR}/${CASE}_${MODE}")
        set_tests_properties(${TEST_NAME} PROPERTIES
            LABELS "parquet;${MODE};positive;integration")
    endforeach()
endforeach()
