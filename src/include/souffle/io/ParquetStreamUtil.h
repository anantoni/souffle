/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file ParquetStreamUtil.h
 *
 * Helpers shared by ReadStreamParquet and WriteStreamParquet.
 *
 ***********************************************************************/

#pragma once

#include "souffle/io/ParquetIO.h"
#include "souffle/utility/ContainerUtil.h"
#include "souffle/utility/json11.h"
#include <cstddef>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace souffle {
namespace parquetio {

/**
 * Build the column list of a relation from its type attributes and the
 * attribute names in the IO `params` JSON. Records and ADTs are stored as their
 * CSV text form (e.g. `[1, "a"]`, `$Branch(2)`, `nil`) in a UTF-8 column.
 */
inline std::vector<ColumnSpec> relationColumns(const std::map<std::string, std::string>& rwOperation,
        const std::vector<std::string>& typeAttributes, std::size_t arity, const json11::Json& params) {
    const auto& names = params["relation"]["params"].array_items();
    const std::string relation = getOr(rwOperation, "name", "?");
    std::vector<ColumnSpec> columns;
    for (std::size_t i = 0; i < arity; ++i) {
        const std::string& type = typeAttributes.at(i);
        std::string name = i < names.size() ? names[i].string_value() : "";
        if (name.empty()) {
            name = "c" + std::to_string(i);
        }
        ColumnKind kind;
        switch (type.empty() ? '?' : type[0]) {
            case 'i': kind = ColumnKind::Signed; break;
            case 'u': kind = ColumnKind::Unsigned; break;
            case 'f': kind = ColumnKind::Float; break;
            case 's': kind = ColumnKind::Symbol; break;
            case 'r':  // records and ADTs: their text form (as in CSV) in a UTF-8 column
            case '+': kind = ColumnKind::Symbol; break;
            default:
                throw std::invalid_argument(
                        "Parquet IO: relation " + relation + ", attribute '" + name + "' has unsupported type " +
                        type + ". Use IO=file for this relation.\n");
        }
        columns.push_back({name, kind});
    }
    return columns;
}

/** Indices of the record and ADT attributes (stored as text). */
inline std::vector<std::size_t> recordColumns(const std::vector<std::string>& typeAttributes, std::size_t arity) {
    std::vector<std::size_t> result;
    for (std::size_t i = 0; i < arity; ++i) {
        const std::string& type = typeAttributes.at(i);
        if (!type.empty() && (type[0] == 'r' || type[0] == '+')) {
            result.push_back(i);
        }
    }
    return result;
}

inline bool parseBoolParameter(
        const std::map<std::string, std::string>& rwOperation, const std::string& key, bool defaultValue) {
    auto it = rwOperation.find(key);
    if (it == rwOperation.end()) {
        return defaultValue;
    }
    if (it->second == "true" || it->second == "1") {
        return true;
    }
    if (it->second == "false" || it->second == "0") {
        return false;
    }
    throw std::invalid_argument(
            "Parquet IO parameter " + key + " must be true or false, got '" + it->second + "'\n");
}

inline std::int64_t parseIntParameter(const std::map<std::string, std::string>& rwOperation,
        const std::string& key, std::int64_t defaultValue, std::int64_t minimum) {
    auto it = rwOperation.find(key);
    if (it == rwOperation.end()) {
        return defaultValue;
    }
    std::size_t used = 0;
    long long value = 0;
    try {
        value = std::stoll(it->second, &used);
    } catch (...) {
        used = 0;
    }
    if (used == 0 || used != it->second.size() || value < minimum) {
        throw std::invalid_argument("Parquet IO parameter " + key + " must be an integer >= " +
                                    std::to_string(minimum) + ", got '" + it->second + "'\n");
    }
    return value;
}

}  // namespace parquetio
}  // namespace souffle
