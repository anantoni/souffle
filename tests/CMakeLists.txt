# Souffle - A Datalog Compiler
# Copyright (c) 2021 The Souffle Developers. All rights reserved
# Licensed under the Universal Permissive License v 1.0 as shown at:
# - https://opensource.org/licenses/UPL
# - <souffle root>/licenses/SOUFFLE-UPL.txt

if (SOUFFLE_TEST_EVALUATION)
    add_subdirectory(evaluation)
endif()
if (SOUFFLE_TEST_EXAMPLES)
    add_subdirectory(example)
endif()
add_subdirectory(semantic)
add_subdirectory(swig)
add_subdirectory(syntactic)
add_subdirectory(interface)
add_subdirectory(provenance)
add_subdirectory(profile)
add_subdirectory(scheduler)
add_subdirectory(link)
add_subdirectory(libsouffle_interface)
if (SOUFFLE_USE_PARQUET)
    add_subdirectory(parquet)
endif()
add_subdirectory(parallel_io)

# Compiled test programs: souffle-compile.py uses link-time optimisation with up to 16 jobs by
# default; under `ctest -jN` that oversubscribes the machine, so tests get SOUFFLE_LTO (2 jobs
# by default; 0 = no LTO). Needs CMake 3.28 (test properties set from this directory).
set(SOUFFLE_TEST_LTO "2" CACHE STRING "SOUFFLE_LTO for compiled test programs (0 = off)")
function(souffle_tests_set_lto dir)
    get_property(tests DIRECTORY "${dir}" PROPERTY TESTS)
    foreach(t IN LISTS tests)
        set_property(TEST "${t}" DIRECTORY "${dir}" APPEND PROPERTY ENVIRONMENT "SOUFFLE_LTO=${SOUFFLE_TEST_LTO}")
    endforeach()
    get_property(subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
    foreach(d IN LISTS subdirs)
        souffle_tests_set_lto("${d}")
    endforeach()
endfunction()
if (NOT CMAKE_VERSION VERSION_LESS 3.28)
    souffle_tests_set_lto("${CMAKE_CURRENT_SOURCE_DIR}")
    souffle_tests_set_lto("${PROJECT_SOURCE_DIR}/src/tests")
endif()
