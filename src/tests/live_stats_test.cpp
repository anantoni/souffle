/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026 The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file live_stats_test.cpp
 *
 * Tests the busy-threads data of live run data (LiveStats.h): process CPU
 * time, the count of threads in state R, the "threads" lines of a session
 * (busy-thread equivalent close to the number of spinning threads), the CPU
 * seconds on stratum_end events, and SOUFFLE_LIVE_THREADS_MS=0 (no lines).
 *
 ***********************************************************************/

#include "tests/test.h"

#include "souffle/utility/LiveStats.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace souffle {
namespace test {

namespace {

/** Spins `n` threads for `ms` milliseconds */
void spin(unsigned n, long ms) {
    std::atomic<bool> stop{false};
    std::vector<std::thread> ts;
    for (unsigned i = 0; i < n; i++) {
        ts.emplace_back([&stop]() {
            volatile std::uint64_t x = 0;
            while (!stop.load(std::memory_order_relaxed)) x = x + 1;
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    stop = true;
    for (auto& t : ts) t.join();
}

std::vector<std::string> readLines(const std::string& path) {
    std::vector<std::string> out;
    std::ifstream in(path);
    std::string l;
    while (std::getline(in, l)) out.push_back(l);
    return out;
}

/** Value of numeric field `key` in a JSON line (-1 if absent) */
double field(const std::string& l, const std::string& key) {
    const std::string k = "\"" + key + "\":";
    const auto p = l.find(k);
    if (p == std::string::npos) return -1;
    return std::atof(l.c_str() + p + k.size());
}

std::string livePath() {
    const char* d = std::getenv("TMPDIR");
    return std::string(d != nullptr && d[0] != 0 ? d : "/tmp") + "/souffle-live-test-" +
           std::to_string(static_cast<long>(::getpid())) + ".jsonl";
}

}  // namespace

TEST(LiveThreads, ProcessCpu) {
    const double c0 = live::detail::processCpuSec();
    spin(2, 200);
    const double c1 = live::detail::processCpuSec();
    // two spinning threads for 0.2 s: about 0.4 s (less if the machine is busy)
    EXPECT_TRUE(c1 - c0 > 0.1);
}

#ifdef __linux__
TEST(LiveThreads, CountTasks) {
    // threads of earlier tests may still be exiting: wait until none runs
    auto alone = live::detail::countTasks(live::detail::threadId());
    for (int i = 0; i < 200 && alone.running > 0; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        alone = live::detail::countTasks(live::detail::threadId());
    }
    EXPECT_TRUE(alone.tasks >= 1);
    // the caller itself is not counted as running
    EXPECT_EQ(alone.running, 0u);
    std::atomic<bool> stop{false};
    std::vector<std::thread> ts;
    for (int i = 0; i < 2; i++) {
        ts.emplace_back([&stop]() {
            volatile std::uint64_t x = 0;
            while (!stop.load(std::memory_order_relaxed)) x = x + 1;
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const auto busy = live::detail::countTasks(live::detail::threadId());
    stop = true;
    for (auto& t : ts) t.join();
    EXPECT_TRUE(busy.tasks >= 3);
    EXPECT_TRUE(busy.running >= 1);
    EXPECT_TRUE(busy.running <= 2);
}

TEST(LiveThreads, SessionLines) {
    const std::string path = livePath();
    ::setenv("SOUFFLE_LIVE_FILE", path.c_str(), 1);
    ::setenv("SOUFFLE_LIVE_MS", "100", 1);
    ::setenv("SOUFFLE_LIVE_THREADS_MS", "100", 1);
    ::unsetenv("SOUFFLE_LIVE");
    live::enable();
    {
        live::Session session("", {}, "test", 4);
        EXPECT_TRUE(live::on());
        live::stratumBegin("spin");
        spin(2, 600);
        live::stratumEnd("spin");
        session.stop();
    }
    const auto lines = readLines(path);
    std::remove(path.c_str());
    int threadLines = 0;
    double maxBusy = 0;
    double busyCpu = 0;  // sum of busy x interval: the CPU seconds the lines account for
    double prevT = 0;
    double lastCpu = 0;
    double stratumCpu = -1;
    bool startHasMs = false;
    double endCpu = -1;
    for (const auto& l : lines) {
        if (l.find("\"ev\":\"start\"") != std::string::npos) startHasMs = field(l, "threads_ms") == 100;
        if (l.find("\"ev\":\"threads\"") != std::string::npos) {
            threadLines++;
            const double t = field(l, "t");
            maxBusy = std::max(maxBusy, field(l, "busy"));
            busyCpu += field(l, "busy") * (t - prevT);
            prevT = t;
            lastCpu = field(l, "cpu");
            EXPECT_TRUE(field(l, "run") >= 0);
            EXPECT_TRUE(field(l, "tasks") >= 1);
            EXPECT_TRUE(field(l, "cpu") >= 0);
            EXPECT_TRUE(field(l, "rss_mb") > 0);
        }
        if (l.find("\"ev\":\"stratum_end\"") != std::string::npos) stratumCpu = field(l, "cpu");
        if (l.find("\"ev\":\"end\"") != std::string::npos) endCpu = field(l, "cpu");
    }
    EXPECT_TRUE(startHasMs);
    // 0.6 s at 100 ms: about 6 lines
    EXPECT_TRUE(threadLines >= 3);
    // two spinning threads: up to about 2 busy threads (fewer on a loaded machine), never far above
    EXPECT_TRUE(maxBusy > 0);
    EXPECT_TRUE(maxBusy <= 3.0);
    // the busy values add up to the CPU time the lines report (rounding of t and busy only)
    EXPECT_TRUE(std::abs(busyCpu - lastCpu) <= 0.05 + 0.05 * lastCpu);
    EXPECT_TRUE(stratumCpu > 0);
    EXPECT_TRUE(endCpu >= stratumCpu);
}

TEST(LiveThreads, ThreadsOff) {
    const std::string path = livePath();
    ::setenv("SOUFFLE_LIVE_FILE", path.c_str(), 1);
    ::setenv("SOUFFLE_LIVE_MS", "50", 1);
    ::setenv("SOUFFLE_LIVE_THREADS_MS", "0", 1);
    live::enable();
    {
        live::Session session("", {}, "test", 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    const auto lines = readLines(path);
    std::remove(path.c_str());
    int threadLines = 0;
    int samples = 0;
    for (const auto& l : lines) {
        if (l.find("\"ev\":\"threads\"") != std::string::npos) threadLines++;
        if (l.find("\"ev\":\"sample\"") != std::string::npos) samples++;
    }
    EXPECT_EQ(threadLines, 0);
    EXPECT_TRUE(samples >= 2);
}
#endif

}  // namespace test
}  // namespace souffle
