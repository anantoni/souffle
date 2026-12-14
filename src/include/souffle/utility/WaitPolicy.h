/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file WaitPolicy.h
 *
 * Passive OpenMP waiting by default.
 *
 * With the default wait policy, libgomp threads spin for a while at every barrier and at the end
 * of every parallel region before they sleep. With many threads and many short parallel regions
 * the spinning costs more wall time than it saves (the spinning threads compete with the working
 * ones for cores and memory bandwidth), and much more CPU time.
 *
 * libgomp reads OMP_WAIT_POLICY once, when it is loaded, before main() runs, so the policy cannot
 * be set from main(). Instead, main() calls defaultPassiveWait() first: if OMP_WAIT_POLICY is not
 * set, it sets it to passive and runs the program again (/proc/self/exe, same arguments). A
 * policy the user has set (any value, also an empty one) is always kept.
 *
 * Environment: SOUFFLE_PASSIVE_WAIT=0 turns it off. SOUFFLE_PASSIVE_WAIT_REEXEC marks the
 * re-executed process (it is removed there); a process that sees it never re-executes, so the
 * program runs again at most once. Linux only; if the re-execution fails, the program goes on
 * with the default policy.
 *
 ***********************************************************************/

#pragma once

#include <cstdlib>
#include <cstring>

#if defined(__linux__)
#include <unistd.h>
#endif

namespace souffle {

inline void defaultPassiveWait([[maybe_unused]] char** argv) {
#if defined(__linux__) && defined(_OPENMP)
    static const char* const guard = "SOUFFLE_PASSIVE_WAIT_REEXEC";
    if (std::getenv(guard) != nullptr) {
        ::unsetenv(guard);
        return;
    }
    if (std::getenv("OMP_WAIT_POLICY") != nullptr) {
        return;
    }
    const char* off = std::getenv("SOUFFLE_PASSIVE_WAIT");
    if (off != nullptr && std::strcmp(off, "0") == 0) {
        return;
    }
    if (argv == nullptr || argv[0] == nullptr) {
        return;
    }
    if (::setenv(guard, "1", 1) != 0) {
        return;
    }
    if (::setenv("OMP_WAIT_POLICY", "passive", 1) == 0) {
        ::execv("/proc/self/exe", argv);
    }
    // not re-executed: go on with the policy libgomp has already read
    ::unsetenv("OMP_WAIT_POLICY");
    ::unsetenv(guard);
#endif
}

}  // namespace souffle
