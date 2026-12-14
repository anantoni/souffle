/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file bulk_insert_allsets_test.cpp
 *
 * The bulk insert tests of bulk_insert_test.cpp on a relation whose indexes are all full-order
 * sets, so the inserts take the all-index path (every index bucketed and inserted at once).
 *
 ***********************************************************************/

#define SOUFFLE_BULK_TEST_ALL_SETS
#include "bulk_insert_test.cpp"
