/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file LiveAutoPlan.h
 *
 * Live data for --autoplan: per chooser site, the number of rounds that ran
 * plan S and plan F so far. Added to a sample line as
 * "ap":{"SITE":[S,F],...} for the sites whose counts changed (all sites in
 * full samples), so the file stays small.
 *
 ***********************************************************************/

#pragma once

#include "souffle/utility/AutoPlan.h"
#include "souffle/utility/LiveStats.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace souffle::live {

/** A Session::Extra that appends the autoplan S/F round counts */
inline Session::Extra autoplanCounts() {
    struct Last {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> v;
    };
    auto last = std::make_shared<Last>();
    return [last](std::string& out, bool full) {
        auto& reg = autoplan::detail::registry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        if (reg.sites.size() > last->v.size()) {
            last->v.resize(reg.sites.size(), {~0ULL, ~0ULL});
        }
        bool first = true;
        for (std::size_t i = 0; i < reg.sites.size(); i++) {
            if (reg.sites[i] == nullptr) continue;
            std::uint64_t s = 0, f = 0;
            reg.sites[i]->roundCounts(s, f);
            if (s + f == 0) continue;
            if (!full && last->v[i].first == s && last->v[i].second == f) continue;
            last->v[i] = {s, f};
            out += first ? ",\"ap\":{" : ",";
            first = false;
            out += '"';
            detail::appendU(out, i);
            out += "\":[";
            detail::appendU(out, s);
            out += ',';
            detail::appendU(out, f);
            out += ']';
        }
        if (!first) out += '}';
    };
}

}  // namespace souffle::live
