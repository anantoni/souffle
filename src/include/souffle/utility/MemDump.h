/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file MemDump.h
 *
 * Diagnosis only (env SOUFFLE_MEM_DUMP=<file>): at every stratum end, and at a loop
 * iteration end once RSS grew by SOUFFLE_MEM_DUMP_STEP_MB (default 4096) over the last
 * dump, appends one JSON line with RSS, the allocator's view (mimalloc mi_process_info,
 * when the program runs on mimalloc) and the bytes held by every relation that reports
 * them: B-tree nodes of its indexes, kept spare nodes (clearKeepNodes) and frozen lookup
 * structures. Walks every tree: slow, never on in timed runs. Off: no cost but one
 * branch per hook.
 *
 ***********************************************************************/

#pragma once

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef __linux__
#include <dlfcn.h>
#endif

namespace souffle {
namespace memdump {

struct Parts {
    std::size_t tree = 0;    // B-tree nodes of all indexes
    std::size_t spare = 0;   // nodes kept for the next bulk load
    std::size_t frozen = 0;  // frozen lookup structure
    std::size_t tuples = 0;
};

struct Rel {
    std::string name;
    const void* obj;
    void (*fn)(const void*, Parts&);
};

template <class T, class = void>
struct HasMemParts : std::false_type {};
template <class T>
struct HasMemParts<T, std::void_t<decltype(std::declval<const T&>().memParts(
                              std::declval<std::size_t&>(), std::declval<std::size_t&>(),
                              std::declval<std::size_t&>()))>> : std::true_type {};

template <class T>
void thunk(const void* o, Parts& p) {
    const T& r = *static_cast<const T*>(o);
    if constexpr (HasMemParts<T>::value) {
        r.memParts(p.tree, p.spare, p.frozen);
        p.tuples = r.size();
    }
}

struct State {
    std::FILE* file = nullptr;
    bool checked = false;
    std::vector<Rel> rels;
    std::size_t lastRss = 0;
    std::size_t step = std::size_t(4096) << 20;
    std::size_t dumps = 0;
};

inline State& state() {
    static State s;
    return s;
}

inline bool on() {
    auto& s = state();
    if (!s.checked) {
        s.checked = true;
        const char* f = std::getenv("SOUFFLE_MEM_DUMP");
        if (f != nullptr && f[0] != 0) {
            s.file = std::fopen(f, "w");
        }
        if (const char* st = std::getenv("SOUFFLE_MEM_DUMP_STEP_MB"); st != nullptr && st[0] != 0) {
            s.step = static_cast<std::size_t>(std::atol(st)) << 20;
        }
    }
    return s.file != nullptr;
}

template <class T>
void add(const char* name, const T* rel) {
    if (!on()) return;
    state().rels.push_back(Rel{name, rel, &thunk<T>});
}

inline std::size_t rss() {
    std::FILE* f = std::fopen("/proc/self/statm", "r");
    if (f == nullptr) return 0;
    unsigned long long total = 0, res = 0;
    const int n = std::fscanf(f, "%llu %llu", &total, &res);
    std::fclose(f);
    return n == 2 ? static_cast<std::size_t>(res) * 4096 : 0;
}

/** where: "stratum_end" or "iter"; what: stratum name */
inline void dump(const char* where, const char* what, double t, bool force) {
    if (!on()) return;
    auto& s = state();
    const std::size_t r = rss();
    if (!force && r < s.lastRss + s.step) return;
    s.lastRss = r;
    s.dumps++;
    std::string l = "{\"t\":" + std::to_string(t) + ",\"where\":\"" + where + "\",\"s\":\"" + what +
                    "\",\"rss_mb\":" + std::to_string(r >> 20);
#ifdef __linux__
    using PI = void (*)(std::size_t*, std::size_t*, std::size_t*, std::size_t*, std::size_t*, std::size_t*,
            std::size_t*, std::size_t*);
    static PI pi = reinterpret_cast<PI>(dlsym(RTLD_DEFAULT, "mi_process_info"));
    if (pi != nullptr) {
        std::size_t el, us, sy, crss, prss, ccommit, pcommit, pf;
        pi(&el, &us, &sy, &crss, &prss, &ccommit, &pcommit, &pf);
        l += ",\"mi_commit_mb\":" + std::to_string(ccommit >> 20) +
             ",\"mi_peak_commit_mb\":" + std::to_string(pcommit >> 20);
    }
#endif
    std::size_t tt = 0, ts = 0, tf = 0;
    std::string rl;
    for (const auto& rel : s.rels) {
        Parts p;
        rel.fn(rel.obj, p);
        tt += p.tree;
        ts += p.spare;
        tf += p.frozen;
        if (p.tree + p.spare + p.frozen >= (std::size_t(64) << 20)) {
            if (!rl.empty()) rl += ',';
            rl += "\"" + rel.name + "\":[" + std::to_string(p.tree >> 20) + "," + std::to_string(p.spare >> 20) +
                  "," + std::to_string(p.frozen >> 20) + "," + std::to_string(p.tuples) + "]";
        }
    }
    l += ",\"tree_mb\":" + std::to_string(tt >> 20) + ",\"spare_mb\":" + std::to_string(ts >> 20) +
         ",\"frozen_mb\":" + std::to_string(tf >> 20) + ",\"rels\":{" + rl + "}}\n";
    std::fputs(l.c_str(), s.file);
    std::fflush(s.file);
}

}  // namespace memdump
}  // namespace souffle
