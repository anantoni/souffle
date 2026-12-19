/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file LiveStats.h
 *
 * Live run data, on by default: a background thread appends one JSON line
 * per interval (default 500 ms) to <output-dir>/souffle-live.jsonl with the
 * elapsed time, current stratum and iteration, RSS and the sizes of the
 * relations whose size is an O(1) counter. Evaluation code only posts small
 * events (stratum begin/end, iteration end with delta sizes, load/store
 * begin/end) to a lock-free list; the sampler thread does all file output.
 * Nothing is printed to stdout/stderr.
 *
 * Rule versions: each sample carries cumulative [seconds, tuples, evaluations]
 * per rule version. Seconds are wall time, read twice per evaluation (once
 * per iteration for rules in a loop). Rules that run together in one
 * RuleGroup (one parallel region) are timed once per group run, and the
 * group's wall time is split among its members in proportion to their
 * measured thread time: the group reads a tick counter (rdtsc) once per task
 * visit of each thread and sums per thread, so members' seconds add up to the
 * group's wall time and rank by the work each did (a member that ran on its
 * own, before the group's region, counts its wall time times the team size).
 * The start event says so ("member_sec":"measured"); samples list the rule
 * versions first seen as group members ("grouped"). Members with the same
 * target split its growth equally. Tuples are the size change of the rule's
 * target (or of its insert buffer: candidates) when that has an O(1) size,
 * else 0.
 *
 * Busy threads: the same sampler thread writes a "threads" line about once per
 * second (SOUFFLE_LIVE_THREADS_MS, default 1000; 0 = off): "busy" = process CPU
 * seconds used since the previous threads line / wall seconds since then (the
 * busy-thread equivalent), "run" = threads in state R (running or runnable) in
 * /proc/self/task/<tid>/stat, not counting the sampler, "tasks" = threads of the
 * process, "cpu" = process CPU seconds so far, RSS, the current stratum and the
 * longest-running rule version being evaluated ("rule"). stratum_end events carry
 * the process CPU seconds used during the stratum ("cpu"), so the viewer computes
 * idle thread-seconds per stratum as jobs x sec - cpu.
 *
 * Off switches: souffle --no-live (no hooks generated), the compiled
 * program's --no-live, or SOUFFLE_LIVE=0 in the environment.
 * Environment: SOUFFLE_LIVE_MS (interval), SOUFFLE_LIVE_FILE (output path),
 * SOUFFLE_LIVE_THREADS_MS (busy-threads interval).
 * Viewer: souffle-live <file-or-dir>.
 *
 ***********************************************************************/

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "souffle/utility/MemDump.h"

#ifndef _MSC_VER
#include <dirent.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef __linux__
#include <sys/syscall.h>
#endif

namespace souffle::live {

/** A relation the sampler reports: its name and an O(1) size reader */
/** O(1) size of a relation object of type T, through a plain function pointer (generated code:
 *  one instantiation per relation type, not one std::function per relation) */
template <typename T>
std::size_t sizeThunk(const void* obj) {
    return static_cast<const T*>(obj)->size();
}

/** A relation the sampler reports: its name and an O(1) size reader (std::function, or an
 *  object with a sizeThunk) */
struct RelSize {
    std::string name;
    std::function<std::size_t()> size;
    const void* obj = nullptr;
    std::size_t (*fn)(const void*) = nullptr;
    std::size_t get() const {
        return fn != nullptr ? fn(obj) : size();
    }
};

/** One rule version of the program: its target relation and its text */
struct RuleInfo {
    const char* relation;
    const char* text;
};

/** Cumulative cost of one rule version (relaxed atomics: one evaluation at a time per rule);
 *  ns: wall time (RuleGroup members: their share of the group's wall time, in proportion to
 *  their measured thread time) */
struct RuleStat {
    std::atomic<std::uint64_t> ns{0};
    std::atomic<std::uint64_t> tuples{0};
    std::atomic<std::uint64_t> evals{0};
    std::atomic<std::int64_t> since{0};  // start (ns since session start) while evaluating, else 0
    std::atomic<std::uint64_t> iteration{0};
    std::atomic<bool> grouped{false};  // evaluated as a RuleGroup member (seconds: measured share)
};

namespace detail {

struct Event {
    Event* next;
    std::string line;
};

struct State {
    std::atomic<bool> active{false};
    bool requested = false;  // a standalone program (main) or the interpreter asked for it
    bool disabled = false;   // --no-live given to the compiled program
    std::atomic<Event*> head{nullptr};
    std::atomic<std::uint64_t> posted{0};
    std::atomic<std::uint64_t> dropped{0};
    std::atomic<const char*> stratum{""};
    std::atomic<std::uint64_t> stratumOrdinal{0};
    std::atomic<std::uint64_t> iteration{0};
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    // serial hooks only (stratum calls, swaps, loop ends): no contention
    std::mutex serial;
    struct OpenStratum {
        const char* name;
        double t0;    // wall seconds since session start
        double cpu0;  // process CPU seconds
    };
    std::vector<OpenStratum> stratumStack;
    std::string pendingDelta;
    std::size_t pendingCount = 0;
    // rule versions (registerRules)
    const RuleInfo* ruleInfo = nullptr;
    std::size_t ruleCount = 0;
    std::unique_ptr<RuleStat[]> ruleStats;
};

// a plain global (C++17 inline variable): no initialisation guard on the hooks' fast path
inline State globalState;

inline State& state() {
    return globalState;
}

// iteration and load/store events stop after this many lines; samples and stratum events go on
constexpr std::uint64_t maxEvents = 1000000;

inline std::int64_t nowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - state().start)
                   .count() +
           1;  // never 0 (0 = not active)
}

inline double now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - state().start).count();
}

inline void appendEscaped(std::string& out, const char* s) {
    for (; *s != 0; ++s) {
        const char c = *s;
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (static_cast<unsigned char>(c) < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
            out += buf;
        } else {
            out += c;
        }
    }
}

inline void appendStr(std::string& out, const char* s) {
    out += '"';
    appendEscaped(out, s);
    out += '"';
}

inline void appendNum(std::string& out, double v, const char* fmt = "%.3f") {
    char buf[32];
    std::snprintf(buf, sizeof(buf), fmt, v);
    out += buf;
}

inline void appendU(std::string& out, std::uint64_t v) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(v));
    out += buf;
}

/** Starts an event line: {"t":T,"ev":"KIND" */
inline std::string begin(const char* kind) {
    std::string l;
    l.reserve(96);
    l += "{\"t\":";
    appendNum(l, now());
    l += ",\"ev\":\"";
    l += kind;
    l += '"';
    return l;
}

/** Pushes a finished line (without the closing brace) to the lock-free list */
inline void post(std::string&& line, bool essential) {
    auto& s = state();
    if (!essential && s.posted.load(std::memory_order_relaxed) >= maxEvents) {
        s.dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    s.posted.fetch_add(1, std::memory_order_relaxed);
    line += "}\n";
    auto* e = new Event{nullptr, std::move(line)};
    Event* h = s.head.load(std::memory_order_relaxed);
    do {
        e->next = h;
    } while (!s.head.compare_exchange_weak(h, e, std::memory_order_release, std::memory_order_relaxed));
}

inline std::size_t maxRssBytes() {
#ifndef _MSC_VER
    struct rusage u;
    if (getrusage(RUSAGE_SELF, &u) != 0) return 0;
    return static_cast<std::size_t>(u.ru_maxrss) * 1024;  // Linux: kB
#else
    return 0;
#endif
}

inline std::size_t rssBytes() {
#ifndef _MSC_VER
    std::FILE* f = std::fopen("/proc/self/statm", "r");
    if (f == nullptr) return 0;
    unsigned long long total = 0, res = 0;
    const int n = std::fscanf(f, "%llu %llu", &total, &res);
    std::fclose(f);
    if (n != 2) return 0;
    return static_cast<std::size_t>(res) * static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
#else
    return 0;
#endif
}

/** CPU seconds (user + system) used by all threads of the process so far */
inline double processCpuSec() {
#if defined(CLOCK_PROCESS_CPUTIME_ID) && !defined(_MSC_VER)
    struct timespec ts;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0) return 0;
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
#else
    return std::clock() / static_cast<double>(CLOCKS_PER_SEC);
#endif
}

/** Threads of the process and how many of them are in state R (running or runnable) */
struct TaskCount {
    std::uint32_t tasks = 0;
    std::uint32_t running = 0;
};

/**
 * Reads /proc/self/task/<tid>/stat of every thread (one small read each); the thread with id
 * `skip` (the caller) is counted in tasks but not in running. Linux only (elsewhere: zeros).
 */
inline TaskCount countTasks(long skip) {
    TaskCount c;
#ifdef __linux__
    DIR* d = ::opendir("/proc/self/task");
    if (d == nullptr) return c;
    const int dfd = ::dirfd(d);
    char path[32];
    char buf[512];
    while (struct dirent* de = ::readdir(d)) {
        if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
        const std::size_t len = std::strlen(de->d_name);
        if (len > 20) continue;
        std::memcpy(path, de->d_name, len);
        std::memcpy(path + len, "/stat", 6);
        const int fd = ::openat(dfd, path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;  // the thread just exited
        const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
        ::close(fd);
        if (n <= 0) continue;
        buf[n] = 0;
        // "tid (comm) S ...": comm may hold spaces and parentheses, the state follows the last ')'
        const char* p = std::strrchr(buf, ')');
        if (p == nullptr || p[1] != ' ') continue;
        c.tasks++;
        if (p[2] == 'R' && std::atol(de->d_name) != skip) c.running++;
    }
    ::closedir(d);
#else
    (void)skip;
#endif
    return c;
}

inline long threadId() {
#if defined(__linux__) && defined(SYS_gettid)
    return static_cast<long>(::syscall(SYS_gettid));
#else
    return -1;
#endif
}

}  // namespace detail

/** Whether a live session runs (hooks check this first) */
inline bool on() {
    return __builtin_expect(detail::globalState.active.load(std::memory_order_relaxed), 0);
}

/** SOUFFLE_LIVE=0 / off / false / no disables live data */
inline bool envAllows() {
    const char* e = std::getenv("SOUFFLE_LIVE");
    if (e == nullptr || e[0] == 0) return true;
    return !(std::strcmp(e, "0") == 0 || std::strcmp(e, "off") == 0 || std::strcmp(e, "false") == 0 ||
             std::strcmp(e, "no") == 0 || std::strcmp(e, "OFF") == 0 || std::strcmp(e, "FALSE") == 0);
}

/** Turns live data on for this process (a program embedded through SouffleInterface calls this) */
inline void enable() {
    detail::state().requested = true;
}

/**
 * Standalone compiled program: turns live data on and removes --no-live from the arguments
 * (before option parsing; --no-live turns it off); returns the new argc
 */
inline int stripArgs(int argc, char** argv) {
    enable();
    int j = 1;
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "--no-live") == 0) {
            detail::state().disabled = true;
        } else {
            argv[j++] = argv[i];
        }
    }
    if (j < argc) argv[j] = nullptr;
    return j;
}

inline bool allowed() {
    return detail::state().requested && !detail::state().disabled && envAllows();
}

/** Adds v to a counter that only one thread updates at a time (readers: the sampler) */
inline void bump(std::atomic<std::uint64_t>& c, std::uint64_t v) {
    c.store(c.load(std::memory_order_relaxed) + v, std::memory_order_relaxed);
}

/** Registers the rule versions (before the session starts); ids index the table */
inline void registerRules(const RuleInfo* table, std::size_t n) {
    auto& s = detail::state();
    if (s.active.load()) return;
    if (s.ruleCount != n || s.ruleStats == nullptr) {
        s.ruleStats.reset(n > 0 ? new RuleStat[n] : nullptr);
    } else {
        for (std::size_t i = 0; i < n; i++) {
            s.ruleStats[i].ns = 0;
            s.ruleStats[i].tuples = 0;
            s.ruleStats[i].evals = 0;
            s.ruleStats[i].since = 0;
            s.ruleStats[i].grouped = false;
        }
    }
    s.ruleInfo = table;
    s.ruleCount = n;
}

/**
 * Times one evaluation of rule version `id` (two clock reads) and counts the tuples it added
 * as the size change of its target (an O(1) counter; nullptr: not counted). No per-tuple work.
 */
template <typename Rel>
struct RuleScope {
    RuleStat* stat = nullptr;
    const Rel* rel;
    std::size_t n0 = 0;
    std::int64_t t0 = 0;
    RuleScope(std::size_t id, const Rel* rel) : rel(rel) {
        if (!on()) return;
        auto& s = detail::state();
        if (id >= s.ruleCount) return;
        stat = &s.ruleStats[id];
        if (rel != nullptr) n0 = rel->size();
        t0 = detail::nowNs();
        stat->iteration.store(s.iteration.load(std::memory_order_relaxed), std::memory_order_relaxed);
        stat->since.store(t0, std::memory_order_relaxed);
    }
    ~RuleScope() {
        if (stat == nullptr) return;
        const std::int64_t t1 = detail::nowNs();
        // one evaluation of a rule version at a time: plain relaxed updates, no locked adds
        stat->since.store(0, std::memory_order_relaxed);
        bump(stat->ns, static_cast<std::uint64_t>(t1 - t0));
        bump(stat->evals, 1);
        if (rel != nullptr) {
            const std::size_t n1 = rel->size();
            if (n1 > n0) bump(stat->tuples, n1 - n0);
        }
    }
    RuleScope(const RuleScope&) = delete;
    RuleScope& operator=(const RuleScope&) = delete;
};

#if defined(__GNUC__) || defined(__clang__)
#define SOUFFLE_LIVE_COLD __attribute__((noinline, cold))
#else
#define SOUFFLE_LIVE_COLD
#endif

/**
 * One evaluation of a rule version in generated code, as a plain value (no destructor, so no
 * cleanup path in the generated functions): ruleBegin(..) before the rule, ruleEnd(..) after it.
 * Off: one relaxed load and a branch each; the work is in out-of-line cold functions.
 */
struct RuleMark {
    RuleStat* stat;
    std::size_t n0;
    std::int64_t t0;
};

namespace detail {
template <typename Rel>
SOUFFLE_LIVE_COLD RuleMark ruleBeginSlow(std::size_t id, const Rel* rel) {
    auto& s = state();
    if (id >= s.ruleCount) return RuleMark{nullptr, 0, 0};
    RuleStat* stat = &s.ruleStats[id];
    const std::size_t n0 = rel != nullptr ? rel->size() : 0;
    const std::int64_t t0 = nowNs();
    stat->iteration.store(s.iteration.load(std::memory_order_relaxed), std::memory_order_relaxed);
    stat->since.store(t0, std::memory_order_relaxed);
    return RuleMark{stat, n0, t0};
}

template <typename Rel>
SOUFFLE_LIVE_COLD void ruleEndSlow(const RuleMark& m, const Rel* rel) {
    const std::int64_t ns = nowNs() - m.t0;
    // one evaluation of a rule version at a time: plain relaxed updates, no locked adds
    m.stat->since.store(0, std::memory_order_relaxed);
    bump(m.stat->ns, static_cast<std::uint64_t>(ns));
    bump(m.stat->evals, 1);
    if (rel != nullptr) {
        const std::size_t n1 = rel->size();
        if (n1 > m.n0) bump(m.stat->tuples, n1 - m.n0);
    }
}

}  // namespace detail

/** Start of one evaluation of rule version `id`; tuples = size change of rel (nullptr: none) */
template <typename Rel>
inline RuleMark ruleBegin(std::size_t id, const Rel* rel) {
    if (!on()) return RuleMark{nullptr, 0, 0};
    return detail::ruleBeginSlow(id, rel);
}

/** End of the evaluation started by m: adds wall time, 1 evaluation and the new tuples */
template <typename Rel>
inline void ruleEnd(const RuleMark& m, const Rel* rel) {
    if (m.stat != nullptr) detail::ruleEndSlow(m, rel);
}

/**
 * Rules of a RuleGroup run concurrently in one parallel region, so they are timed and counted
 * once per group run, not per rule: groupBegin() reads the clock once (0 when off); then, only
 * when on, the generated code reads each distinct target's size once (sizeOf) and opens the
 * members (memberBegin, no clock read). The group (souffle::BasicRuleGroup<N>) measures each
 * member's thread time in ticks. After the group and its flushes the generated code reads the
 * clock once (groupWall) and each target's size once (grown), and memberCost(..) gives each
 * member its share of the group's wall time in proportion to its ticks (equal shares if no
 * ticks were counted), 1 evaluation and an equal share of its target's growth (members with
 * the same target split it).
 */
inline std::int64_t groupBegin() {
    return on() ? detail::nowNs() : 0;
}

template <typename Rel>
inline std::size_t sizeOf(const Rel* rel) {
    return rel != nullptr ? rel->size() : 0;
}

template <typename Rel>
inline std::size_t grown(const Rel* rel, std::size_t n0) {
    const std::size_t n1 = sizeOf(rel);
    return n1 > n0 ? n1 - n0 : 0;
}

SOUFFLE_LIVE_COLD inline void memberBegin(std::size_t id, std::int64_t group) {
    auto& s = detail::state();
    if (id >= s.ruleCount) return;
    RuleStat& r = s.ruleStats[id];
    r.iteration.store(s.iteration.load(std::memory_order_relaxed), std::memory_order_relaxed);
    r.since.store(group, std::memory_order_relaxed);
    if (!r.grouped.load(std::memory_order_relaxed)) r.grouped.store(true, std::memory_order_relaxed);
}

/** Wall time of the group run that started at `group` (ns) */
SOUFFLE_LIVE_COLD inline std::int64_t groupWall(std::int64_t group) {
    return detail::nowNs() - group;
}

/**
 * End of a group member: its share of the group's wall time `wall` is wall * ticks / total
 * (wall / members if total is 0), plus 1 evaluation and `tuples`
 */
SOUFFLE_LIVE_COLD inline void memberCost(std::size_t id, std::int64_t wall, std::uint64_t ticks,
        std::uint64_t total, std::size_t members, std::size_t tuples) {
    auto& s = detail::state();
    if (id >= s.ruleCount) return;
    std::uint64_t share;
    if (total > 0) {
        share = static_cast<std::uint64_t>(static_cast<long double>(wall > 0 ? wall : 0) *
                                           static_cast<long double>(ticks) / static_cast<long double>(total));
    } else {
        share = static_cast<std::uint64_t>(wall > 0 ? wall : 0) / (members > 0 ? members : 1);
    }
    RuleStat& r = s.ruleStats[id];
    r.since.store(0, std::memory_order_relaxed);
    bump(r.ns, share);
    bump(r.evals, 1);
    bump(r.tuples, tuples);
}

/** A target without a cheap size: time and evaluations only */
struct NoSize {
    std::size_t size() const {
        return 0;
    }
};

// -- hooks (call only when on()) --

inline void stratumBegin(const char* name) {
    auto& s = detail::state();
    const std::uint64_t k = s.stratumOrdinal.fetch_add(1, std::memory_order_relaxed) + 1;
    s.stratum.store(name, std::memory_order_relaxed);
    s.iteration.store(0, std::memory_order_relaxed);
    std::string l = detail::begin("stratum_begin");
    {
        std::lock_guard<std::mutex> lock(s.serial);
        s.stratumStack.push_back({name, detail::now(), detail::processCpuSec()});
    }
    l += ",\"s\":";
    detail::appendStr(l, name);
    l += ",\"k\":";
    detail::appendU(l, k);
    detail::post(std::move(l), true);
}

inline void stratumEnd(const char* name) {
    auto& s = detail::state();
    double t0 = 0;
    double cpu0 = -1;
    {
        std::lock_guard<std::mutex> lock(s.serial);
        if (!s.stratumStack.empty()) {
            t0 = s.stratumStack.back().t0;
            cpu0 = s.stratumStack.back().cpu0;
            s.stratumStack.pop_back();
        }
    }
    std::string l = detail::begin("stratum_end");
    l += ",\"s\":";
    detail::appendStr(l, name);
    l += ",\"sec\":";
    detail::appendNum(l, detail::now() - t0);
    if (cpu0 >= 0) {
        // process CPU seconds used while the stratum ran (all threads)
        l += ",\"cpu\":";
        detail::appendNum(l, detail::processCpuSec() - cpu0);
    }
    detail::post(std::move(l), true);
    s.stratum.store("", std::memory_order_relaxed);
    if (memdump::on()) memdump::dump("stratum_end", name, detail::now(), true);
}

/** After a swap: the delta relation now holds the tuples new in this iteration (empty deltas
 *  are left out of the iteration event: they made most of the file in long fixpoints) */
inline void noteDelta(const char* name, std::size_t n) {
    if (n == 0) return;
    auto& s = detail::state();
    std::lock_guard<std::mutex> lock(s.serial);
    if (s.pendingCount++ > 0) s.pendingDelta += ',';
    detail::appendStr(s.pendingDelta, name);
    s.pendingDelta += ':';
    detail::appendU(s.pendingDelta, n);
}

/** End of iteration `iter` (0-based) of the current loop */
inline void iterEnd(std::uint64_t iter) {
    auto& s = detail::state();
    s.iteration.store(iter + 1, std::memory_order_relaxed);
    if (memdump::on()) memdump::dump("iter", s.stratum.load(std::memory_order_relaxed), detail::now(), false);
    std::string delta;
    {
        std::lock_guard<std::mutex> lock(s.serial);
        delta.swap(s.pendingDelta);
        s.pendingCount = 0;
    }
    if (s.posted.load(std::memory_order_relaxed) >= detail::maxEvents) {
        s.dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    std::string l = detail::begin("iter");
    l += ",\"s\":";
    detail::appendStr(l, s.stratum.load(std::memory_order_relaxed));
    l += ",\"i\":";
    detail::appendU(l, iter);
    l += ",\"delta\":{";
    l += delta;
    l += '}';
    detail::post(std::move(l), false);
}

/** Load/store begin; returns the start time for ioEnd */
inline double ioBegin(const char* kind, const char* rel) {
    std::string l = detail::begin("io");
    l += ",\"op\":\"";
    l += kind;
    l += "_begin\",\"rel\":";
    detail::appendStr(l, rel);
    const double t = detail::now();
    detail::post(std::move(l), false);
    return t;
}

inline void ioEnd(const char* kind, const char* rel, std::size_t n, double t0) {
    std::string l = detail::begin("io");
    l += ",\"op\":\"";
    l += kind;
    l += "_end\",\"rel\":";
    detail::appendStr(l, rel);
    l += ",\"n\":";
    detail::appendU(l, n);
    l += ",\"sec\":";
    detail::appendNum(l, detail::now() - t0, "%.4f");
    detail::post(std::move(l), false);
}

/** Scoped load/store events */
struct IoScope {
    const char* kind;
    const char* rel;
    std::function<std::size_t()> size;
    const void* obj = nullptr;
    std::size_t (*fn)(const void*) = nullptr;
    double t0 = 0;
    bool active;
    IoScope(const char* kind, const char* rel, std::function<std::size_t()> size)
            : kind(kind), rel(rel), size(std::move(size)), active(on()) {
        if (active) t0 = ioBegin(kind, rel);
    }
    /** generated code: size through a sizeThunk (obj nullptr: no size) */
    IoScope(const char* kind, const char* rel, const void* obj, std::size_t (*fn)(const void*))
            : kind(kind), rel(rel), obj(obj), fn(fn), active(on()) {
        if (active) t0 = ioBegin(kind, rel);
    }
    ~IoScope() {
        if (active && on()) ioEnd(kind, rel, fn != nullptr ? fn(obj) : (size ? size() : 0), t0);
    }
};

/**
 * One live session: opens the output file and runs the sampler thread until stop().
 * Only one session runs at a time; a second one is inert.
 */
class Session {
public:
    using Extra = std::function<void(std::string&, bool full)>;

    Session(const std::string& outputDir, std::vector<RelSize> rels, const std::string& program,
            std::size_t jobs, Extra extra = nullptr)
            : rels(std::move(rels)), extra(std::move(extra)) {
        auto& s = detail::state();
        if (!allowed() || s.active.load()) return;
        std::string path;
        if (const char* f = std::getenv("SOUFFLE_LIVE_FILE"); f != nullptr && f[0] != 0) {
            path = f;
        } else if (outputDir.empty() || outputDir == "-") {
            path = "souffle-live.jsonl";
        } else {
            path = outputDir + "/souffle-live.jsonl";
        }
        file = std::fopen(path.c_str(), "w");
#ifndef _MSC_VER
        if (file == nullptr && !outputDir.empty() && outputDir != "-") {
            ::mkdir(outputDir.c_str(), 0777);
            file = std::fopen(path.c_str(), "w");
        }
#endif
        if (file == nullptr) return;  // silently off: no printing from the engine
        intervalMs = 500;
        if (const char* ms = std::getenv("SOUFFLE_LIVE_MS"); ms != nullptr) {
            const long v = std::atol(ms);
            if (v >= 10) intervalMs = v;
        }
        if (const char* ms = std::getenv("SOUFFLE_LIVE_THREADS_MS"); ms != nullptr && ms[0] != 0) {
            const long v = std::atol(ms);
            threadsMs = v <= 0 ? 0 : (v < 50 ? 50 : v);
        }
        last.assign(this->rels.size(), static_cast<std::size_t>(-1));
        s.start = std::chrono::steady_clock::now();
        thrPrevT = 0;
        thrPrevCpu = detail::processCpuSec();
        cpuAtStart = thrPrevCpu;
        s.posted.store(0);
        s.dropped.store(0);
        s.stratumOrdinal.store(0);
        s.iteration.store(0);
        s.stratum.store("");
        std::string l = "{\"t\":0.000,\"ev\":\"start\",\"program\":";
        detail::appendStr(l, program.c_str());
        l += ",\"jobs\":";
        detail::appendU(l, jobs);
        l += ",\"interval_ms\":";
        detail::appendU(l, intervalMs);
        l += ",\"relations\":";
        detail::appendU(l, this->rels.size());
#ifndef _MSC_VER
        l += ",\"pid\":";
        detail::appendU(l, static_cast<std::uint64_t>(::getpid()));
#endif
        l += ",\"member_sec\":\"measured\"";
        l += ",\"threads_ms\":";
        detail::appendU(l, static_cast<std::uint64_t>(threadsMs));
        l += ",\"ncpu\":";
        detail::appendU(l, std::thread::hardware_concurrency());
        l += ",\"unix_time\":";
        detail::appendU(l, static_cast<std::uint64_t>(std::time(nullptr)));
        l += "}\n";
        if (s.ruleCount > 0) {
            // one-time map: rule version id -> target relation and rule text
            l += "{\"t\":0.000,\"ev\":\"rules\",\"rules\":[";
            for (std::size_t i = 0; i < s.ruleCount; i++) {
                if (i > 0) l += ',';
                l += '[';
                detail::appendU(l, i);
                l += ',';
                detail::appendStr(l, s.ruleInfo[i].relation);
                l += ',';
                detail::appendStr(l, s.ruleInfo[i].text);
                l += ']';
            }
            l += "]}\n";
            lastRule.assign(s.ruleCount, 0);
            shownGrouped.assign(s.ruleCount, 0);
        }
        std::fwrite(l.data(), 1, l.size(), file);
        std::fflush(file);
        s.active.store(true);
        running = true;
        thread = std::thread([this]() { loop(); });
    }

    ~Session() {
        stop();
    }

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    void stop() {
        if (!running) return;
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
        }
        cv.notify_all();
        thread.join();
        running = false;
        detail::state().active.store(false);
        // the last events posted between the final drain and the flag
        drain(buf);
        std::string l = detail::begin("end");
        l += ",\"rss_mb\":";
        detail::appendNum(l, detail::rssBytes() / 1048576.0, "%.1f");
        l += ",\"peak_rss_mb\":";
        detail::appendNum(l, peakRss / 1048576.0, "%.1f");
        l += ",\"cpu\":";
        detail::appendNum(l, detail::processCpuSec() - cpuAtStart);
        l += ",\"events\":";
        detail::appendU(l, detail::state().posted.load());
        l += ",\"dropped\":";
        detail::appendU(l, detail::state().dropped.load());
        l += "}\n";
        buf += l;
        std::fwrite(buf.data(), 1, buf.size(), file);
        std::fclose(file);
        file = nullptr;
    }

private:
    void drain(std::string& out) {
        detail::Event* e = detail::state().head.exchange(nullptr, std::memory_order_acquire);
        // the list is newest first
        detail::Event* rev = nullptr;
        while (e != nullptr) {
            detail::Event* n = e->next;
            e->next = rev;
            rev = e;
            e = n;
        }
        while (rev != nullptr) {
            out += rev->line;
            detail::Event* n = rev->next;
            delete rev;
            rev = n;
        }
    }

    void sample(std::string& out) {
        auto& s = detail::state();
        const bool full = (samples++ % fullEvery) == 0;
        const std::size_t rss = detail::rssBytes();
        if (rss > peakRss) peakRss = rss;
        std::string l = detail::begin("sample");
        l += ",\"s\":";
        detail::appendStr(l, s.stratum.load(std::memory_order_relaxed));
        l += ",\"k\":";
        detail::appendU(l, s.stratumOrdinal.load(std::memory_order_relaxed));
        l += ",\"i\":";
        detail::appendU(l, s.iteration.load(std::memory_order_relaxed));
        l += ",\"rss_mb\":";
        detail::appendNum(l, rss / 1048576.0, "%.1f");
        l += ",\"maxrss_mb\":";
        detail::appendNum(l, detail::maxRssBytes() / 1048576.0, "%.1f");
        if (full) l += ",\"full\":1";
        l += ",\"sizes\":{";
        bool first = true;
        for (std::size_t i = 0; i < rels.size(); i++) {
            const std::size_t n = rels[i].get();
            if (!full && n == last[i]) continue;
            last[i] = n;
            if (!first) l += ',';
            first = false;
            detail::appendStr(l, rels[i].name.c_str());
            l += ':';
            detail::appendU(l, n);
        }
        l += '}';
        if (s.ruleCount > 0) {
            // rule versions: cumulative [seconds, tuples, evaluations], changed ones (all if full)
            const std::int64_t tnow = detail::nowNs();
            std::string active;
            l += ",\"rules\":{";
            first = true;
            for (std::size_t i = 0; i < s.ruleCount; i++) {
                const RuleStat& r = s.ruleStats[i];
                const std::int64_t since = r.since.load(std::memory_order_relaxed);
                if (since != 0) {
                    active += active.empty() ? "[" : ",[";
                    detail::appendU(active, i);
                    active += ',';
                    detail::appendNum(active, (tnow - since) * 1e-9);
                    active += ',';
                    detail::appendU(active, r.iteration.load(std::memory_order_relaxed));
                    active += ']';
                }
                const std::uint64_t ev = r.evals.load(std::memory_order_relaxed);
                if (ev == 0 || (!full && ev == lastRule[i])) continue;
                lastRule[i] = ev;
                if (!first) l += ',';
                first = false;
                l += '"';
                detail::appendU(l, i);
                l += "\":[";
                detail::appendNum(l, r.ns.load(std::memory_order_relaxed) * 1e-9, "%.4f");
                l += ',';
                detail::appendU(l, r.tuples.load(std::memory_order_relaxed));
                l += ',';
                detail::appendU(l, ev);
                l += ']';
            }
            l += "},\"active\":[";
            l += active;
            l += ']';
            // rule versions first seen as RuleGroup members since the last sample
            std::string grouped;
            for (std::size_t i = 0; i < s.ruleCount; i++) {
                if (shownGrouped[i] == 0 && s.ruleStats[i].grouped.load(std::memory_order_relaxed)) {
                    shownGrouped[i] = 1;
                    if (!grouped.empty()) grouped += ',';
                    detail::appendU(grouped, i);
                }
            }
            if (!grouped.empty()) {
                l += ",\"grouped\":[";
                l += grouped;
                l += ']';
            }
        }
        if (extra) extra(l, full);
        l += "}\n";
        out += l;
    }

    /** One "threads" line: busy-thread equivalent since the last one, threads in state R */
    void threads(std::string& out) {
        auto& s = detail::state();
        const double t = detail::now();
        const double cpu = detail::processCpuSec();
        const double dt = t - thrPrevT;
        const double busy = dt > 1e-6 ? (cpu - thrPrevCpu) / dt : 0.0;
        thrPrevT = t;
        thrPrevCpu = cpu;
        if (samplerTid == 0) samplerTid = detail::threadId();
        const detail::TaskCount tc = detail::countTasks(samplerTid);
        const std::size_t rss = detail::rssBytes();
        if (rss > peakRss) peakRss = rss;
        std::string l = detail::begin("threads");
        l += ",\"s\":";
        detail::appendStr(l, s.stratum.load(std::memory_order_relaxed));
        l += ",\"k\":";
        detail::appendU(l, s.stratumOrdinal.load(std::memory_order_relaxed));
        l += ",\"busy\":";
        detail::appendNum(l, busy < 0 ? 0.0 : busy, "%.2f");
        l += ",\"run\":";
        detail::appendU(l, tc.running);
        l += ",\"tasks\":";
        detail::appendU(l, tc.tasks);
        l += ",\"cpu\":";
        detail::appendNum(l, cpu - cpuAtStart);
        l += ",\"rss_mb\":";
        detail::appendNum(l, rss / 1048576.0, "%.1f");
        // the rule version evaluating for the longest time now, if any
        std::int64_t oldest = 0;
        std::size_t rule = 0;
        for (std::size_t i = 0; i < s.ruleCount; i++) {
            const std::int64_t since = s.ruleStats[i].since.load(std::memory_order_relaxed);
            if (since != 0 && (oldest == 0 || since < oldest)) {
                oldest = since;
                rule = i;
            }
        }
        if (oldest != 0) {
            l += ",\"rule\":";
            detail::appendU(l, rule);
        }
        l += "}\n";
        out += l;
    }

    void loop() {
        using clock = std::chrono::steady_clock;
        clock::time_point nextSample = clock::now();
        clock::time_point nextThreads = nextSample + std::chrono::milliseconds(threadsMs);
        std::unique_lock<std::mutex> lock(mutex);
        while (true) {
            lock.unlock();
            buf.clear();
            const clock::time_point tnow = clock::now();
            if (tnow >= nextSample) {
                drain(buf);
                sample(buf);
                nextSample = tnow + std::chrono::milliseconds(intervalMs);
            }
            if (threadsMs > 0 && tnow >= nextThreads) {
                threads(buf);
                nextThreads = tnow + std::chrono::milliseconds(threadsMs);
            }
            if (!buf.empty()) {
                std::fwrite(buf.data(), 1, buf.size(), file);
                std::fflush(file);
            }
            buf.clear();
            lock.lock();
            if (stopping) break;
            const clock::time_point until = threadsMs > 0 ? std::min(nextSample, nextThreads) : nextSample;
            cv.wait_until(lock, until, [this]() { return stopping; });
            if (stopping) {
                // one final sample with the end state
                lock.unlock();
                drain(buf);
                sample(buf);
                if (threadsMs > 0) threads(buf);
                lock.lock();
                break;
            }
        }
    }

    std::vector<RelSize> rels;
    Extra extra;
    std::vector<std::size_t> last;
    std::vector<std::uint64_t> lastRule;
    std::vector<char> shownGrouped;
    std::FILE* file = nullptr;
    long intervalMs = 500;
    long threadsMs = 1000;  // busy-threads lines (0: off)
    double thrPrevT = 0;
    double thrPrevCpu = 0;
    double cpuAtStart = 0;
    long samplerTid = 0;
    std::uint64_t samples = 0;
    static constexpr std::uint64_t fullEvery = 60;
    std::size_t peakRss = 0;
    std::string buf;
    bool running = false;
    bool stopping = false;
    std::mutex mutex;
    std::condition_variable cv;
    std::thread thread;
};

}  // namespace souffle::live
