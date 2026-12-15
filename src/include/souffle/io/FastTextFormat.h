/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file FastTextFormat.h
 *
 * Text form of values without iostreams: the column types resolved once into
 * a small tree of nodes, values appended to a string. Produces exactly the text
 * of WriteStream::outputRecord() and of writing integers, unsigned values and
 * symbols to an ostream (no quoting). Used by the CSV writer for whole rows and
 * by the Parquet writer for the text of record columns.
 *
 ***********************************************************************/

#pragma once

#include "souffle/RamTypes.h"
#include "souffle/RecordTable.h"
#include "souffle/SymbolTable.h"
#include "souffle/utility/json11.h"
#include <cstddef>
#include <map>
#include <string>
#include <type_traits>
#include <vector>

namespace souffle {

class FastTextFormat {
public:
    /**
     * Node for a column of type attribute `type` (`types` is the "types" JSON of the relation);
     * -1 if this formatter does not handle it (floats, ADTs). Nothing is added on failure.
     */
    int addColumn(const std::string& type, const json11::Json& types) {
        const std::size_t before = nodes.size();
        std::map<std::string, int> records;
        const int node = nodeOf(type, types, records);
        if (node < 0) {
            nodes.resize(before);
        }
        return node;
    }

    void clear() {
        nodes.clear();
    }

    template <typename Int>
    static void appendDecimal(std::string& out, Int value) {
        using U = std::make_unsigned_t<Int>;
        char buf[3 * sizeof(Int) + 2];
        char* const end = buf + sizeof(buf);
        char* p = end;
        const bool negative = value < 0;
        U u = negative ? static_cast<U>(U(0) - static_cast<U>(value)) : static_cast<U>(value);
        do {
            *--p = static_cast<char>('0' + u % 10);
            u /= 10;
        } while (u != 0);
        if (negative) {
            *--p = '-';
        }
        out.append(p, static_cast<std::size_t>(end - p));
    }

    /** Append the text of `value` of node `node`. */
    void append(std::string& out, int node, RamDomain value, const SymbolTable& symbolTable,
            const RecordTable& recordTable) const {
        const Node& n = nodes[static_cast<std::size_t>(node)];
        switch (n.kind) {
            case 'i': appendDecimal(out, value); break;
            case 'u': appendDecimal(out, ramBitCast<RamUnsigned>(value)); break;
            case 's': out.append(symbolTable.decode(value)); break;
            default: {
                if (value == 0) {
                    out.append("nil", 3);
                    break;
                }
                const RamDomain* fields = recordTable.unpack(value, n.arity);
                out.push_back('[');
                for (std::size_t i = 0; i < n.arity; ++i) {
                    if (i > 0) {
                        out.append(", ", 2);
                    }
                    append(out, n.elems[i], fields[i], symbolTable, recordTable);
                }
                out.push_back(']');
            }
        }
    }

private:
    struct Node {
        char kind = 0;           // 'i', 'u', 's' or 'r'
        std::size_t arity = 0;   // records: number of fields
        std::vector<int> elems;  // records: node of each field
    };
    std::vector<Node> nodes;

    int nodeOf(const std::string& type, const json11::Json& types, std::map<std::string, int>& records) {
        if (type.empty()) {
            return -1;
        }
        const char kind = type[0];
        if (kind == 'i' || kind == 'u' || kind == 's') {
            nodes.push_back(Node{kind, 0, {}});
            return static_cast<int>(nodes.size()) - 1;
        }
        if (kind != 'r') {
            return -1;
        }
        auto known = records.find(type);
        if (known != records.end()) {
            return known->second;  // recursive record types refer to their own node
        }
        auto&& info = types["records"][type];
        if (info.is_null() || !info["types"].is_array()) {
            return -1;
        }
        const auto& fieldTypes = info["types"].array_items();
        const auto arityValue = info["arity"].long_value();
        if (arityValue < 0 || static_cast<std::size_t>(arityValue) != fieldTypes.size()) {
            return -1;
        }
        nodes.push_back(Node{'r', fieldTypes.size(), {}});
        const int id = static_cast<int>(nodes.size()) - 1;
        records[type] = id;
        std::vector<int> elems;
        for (const auto& fieldType : fieldTypes) {
            const int e = nodeOf(fieldType.string_value(), types, records);
            if (e < 0) {
                return -1;
            }
            elems.push_back(e);
        }
        nodes[id].elems = std::move(elems);
        return id;
    }
};

}  // namespace souffle
