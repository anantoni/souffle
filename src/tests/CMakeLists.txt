# Souffle - A Datalog Compiler
# Copyright (c) 2021 The Souffle Developers. All rights reserved
# Licensed under the Universal Permissive License v 1.0 as shown at:
# - https://opensource.org/licenses/UPL
# - <souffle root>/licenses/SOUFFLE-UPL.txt

include(SouffleTests)

souffle_add_binary_test(binary_relation_test src SOUFFLE_HEADERS_ONLY)
souffle_add_binary_test(brie_test src SOUFFLE_HEADERS_ONLY)
souffle_add_binary_test(btree_count_test src SOUFFLE_HEADERS_ONLY)
souffle_add_binary_test(btree_multiset_test src SOUFFLE_HEADERS_ONLY)
souffle_add_binary_test(btree_set_test src SOUFFLE_HEADERS_ONLY)
souffle_add_binary_test(bulk_insert_test src SOUFFLE_HEADERS_ONLY)
souffle_add_binary_test(bulk_insert_allsets_test src SOUFFLE_HEADERS_ONLY)
# the bulk insert tests again with one tuple per key range at least: many ranges, also for small inserts
foreach(T bulk_insert bulk_insert_allsets)
    add_test(NAME ${T}_range1 COMMAND test_${T})
    set_tests_properties(${T}_range1 PROPERTIES LABELS "unit_test;src" ENVIRONMENT "SOUFFLE_BULK_RANGE_MIN=1")
endforeach()
souffle_add_binary_test(compiled_tuple_test src SOUFFLE_HEADERS_ONLY)
souffle_add_binary_test(disjoint_set_property_test src SOUFFLE_HEADERS_ONLY)
souffle_add_binary_test(eqrel_datastructure_test src SOUFFLE_HEADERS_ONLY)
souffle_add_binary_test(flyweight_test src SOUFFLE_HEADERS_ONLY)
souffle_add_binary_test(graph_utils_test src SOUFFLE_HEADERS_ONLY)
souffle_add_binary_test(parallel_utils_test src SOUFFLE_HEADERS_ONLY)
souffle_add_binary_test(profile_util_test src SOUFFLE_HEADERS_ONLY)
souffle_add_binary_test(record_table_test src SOUFFLE_HEADERS_ONLY)
souffle_add_binary_test(setlayout_test src SOUFFLE_HEADERS_ONLY)
souffle_add_binary_test(split_loop_test src SOUFFLE_HEADERS_ONLY)
souffle_add_binary_test(rule_group_test src SOUFFLE_HEADERS_ONLY)
souffle_add_binary_test(live_stats_test src SOUFFLE_HEADERS_ONLY)
souffle_add_binary_test(symbol_table_test src SOUFFLE_HEADERS_ONLY)
souffle_add_binary_test(table_test src SOUFFLE_HEADERS_ONLY)
souffle_add_binary_test(util_test src SOUFFLE_HEADERS_ONLY)
souffle_add_binary_test(visitor_test src SOUFFLE_HEADERS_ONLY)
souffle_add_binary_test(getopt_long_test src SOUFFLE_HEADERS_ONLY)
