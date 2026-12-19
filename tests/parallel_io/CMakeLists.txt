# Souffle - A Datalog Compiler
# Copyright (c) 2026 The Souffle Developers. All rights reserved
# Licensed under the Universal Permissive License v 1.0 as shown at:
# - https://opensource.org/licenses/UPL
# - <souffle root>/licenses/SOUFFLE-UPL.txt

# Tests for parallel IO (--io-jobs). Each case runs the same program with
# --io-jobs=1 and with --io-jobs>1 and compares outputs and error messages,
# in interpreted and compiled (-c) mode.

set(PARALLEL_IO_TEST_CASES
    many_relations
    special
    same_file
    same_relation
    errors
    options
    output_flags
)
if (SOUFFLE_USE_PARQUET)
    list(APPEND PARALLEL_IO_TEST_CASES parquet)
endif()

foreach(CASE ${PARALLEL_IO_TEST_CASES})
    foreach(MODE interpreted compiled)
        if (MODE STREQUAL "compiled")
            set(SUFFIX "_c")
        else()
            set(SUFFIX "")
        endif()
        set(TEST_NAME parallel_io/${CASE}${SUFFIX})
        add_test(NAME ${TEST_NAME}
            COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/run_parallel_io_test.py"
                --souffle $<TARGET_FILE:souffle>
                --mode ${MODE}
                --case ${CASE}
                --work "${CMAKE_CURRENT_BINARY_DIR}/${CASE}_${MODE}")
        set_tests_properties(${TEST_NAME} PROPERTIES
            LABELS "parallel_io;${MODE};positive;integration")
    endforeach()
endforeach()
