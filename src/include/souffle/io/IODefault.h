/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file IODefault.h
 *
 * Global default IO type for .input/.output directives that do not name IO=.
 *
 * At compile time (`--io-default`, `--io-default-input`, `--io-default-output`)
 * the IODefaults transformer stores the chosen type in "IO" and marks the
 * directive with "io-default"="true"; a directive that names IO=file is marked
 * "io-default"="file". At run time SOUFFLE_IO_DEFAULT_INPUT / _OUTPUT /
 * SOUFFLE_IO_DEFAULT (most specific first) replace the type of "true" directives,
 * and SOUFFLE_IO_OVERRIDE_INPUT / _OUTPUT / SOUFFLE_IO_OVERRIDE replace the type
 * of both ("--io-override" at compile time), so a compiled program can switch
 * without being rebuilt. Other explicit types (json, sqlite, parquet, stdout) are
 * never changed. resolve() is applied by IOSystem
 * just before a reader or writer is made; it is idempotent (it removes the mark).
 *
 * For a marked directive whose type resolves to parquet (from CSV):
 *  - an explicit filename with a CSV-like extension (.facts, .csv, .tsv, .txt,
 *    optionally followed by .gz) gets the extension .parquet instead;
 *  - outputs default to compression=zstd unless the directive names one;
 *  - inputs fall back to CSV (IO=file) if the .parquet file does not exist but
 *    the original filename, <name>.facts or <name>.csv does.
 *
 ***********************************************************************/

#pragma once

#include <cstdlib>
#include <filesystem>
#include <map>
#include <string>
#include <system_error>

namespace souffle {

class IODefault {
public:
    using Directives = std::map<std::string, std::string>;

    /** Directive key marking that the IO type was not named in the program. */
    static const char* marker() {
        return "io-default";
    }

    /** Normalise a user-given type name: "csv" means the CSV file type "file". */
    static std::string normalise(const std::string& type) {
        if (type == "csv" || type == "facts") {
            return "file";
        }
        return type;
    }

    /** Run-time default (SOUFFLE_IO_DEFAULT*) for inputs (true) or outputs (false); empty if none. */
    static const std::string& envDefault(bool input) {
        static const std::string in = readEnv("SOUFFLE_IO_DEFAULT_INPUT", "SOUFFLE_IO_DEFAULT");
        static const std::string out = readEnv("SOUFFLE_IO_DEFAULT_OUTPUT", "SOUFFLE_IO_DEFAULT");
        return input ? in : out;
    }

    /** Run-time override (SOUFFLE_IO_OVERRIDE*): also replaces an explicit IO=file. */
    static const std::string& envOverride(bool input) {
        static const std::string in = readEnv("SOUFFLE_IO_OVERRIDE_INPUT", "SOUFFLE_IO_OVERRIDE");
        static const std::string out = readEnv("SOUFFLE_IO_OVERRIDE_OUTPUT", "SOUFFLE_IO_OVERRIDE");
        return input ? in : out;
    }

    /** Return the directives with the default IO type applied (unchanged if not marked). */
    static Directives resolve(const Directives& d) {
        auto mark = d.find(marker());
        if (mark == d.end()) {
            return d;
        }
        // "true": the program did not name IO; "file": it named IO=file (only overrides apply)
        const bool named = mark->second == "file";
        Directives r = d;
        r.erase(marker());
        const std::string op = get(r, "operation", "");
        const bool input = op == "input";
        if (!input && op != "output") {
            return r;
        }
        std::string io = get(r, "IO", "file");
        if (io == "stdout" || io == "stdoutprintsize" || io == "stdin") {
            return r;  // -D- and printsize keep their behaviour
        }
        if (!envOverride(input).empty()) {
            io = envOverride(input);
        } else if (!named && !envDefault(input).empty()) {
            io = envDefault(input);
        }
        r["IO"] = io;
        if (io != "parquet") {
            return r;
        }

        const std::string original = get(r, "filename", "");
        if (!original.empty()) {
            r["filename"] = toParquetName(original);
        }
        if (!input) {
            if (r.count("compression") == 0) {
                r["compression"] = "zstd";
            }
            return r;
        }

        // input: fall back to CSV if only a CSV file exists
        const std::string dir = get(r, "fact-dir", ".");
        const std::string name = get(r, "name", "");
        const std::string parquetFile = get(r, "filename", name + ".parquet");
        if (exists(path(dir, parquetFile))) {
            return r;
        }
        for (const std::string& csv : {original, name + ".facts", name + ".csv"}) {
            if (!csv.empty() && exists(path(dir, csv))) {
                r["IO"] = "file";
                r["filename"] = csv;
                return r;
            }
        }
        return r;  // nothing found: the Parquet reader reports the missing .parquet file (or -w)
    }

    /** Replace a CSV-like extension by .parquet (or append .parquet). */
    static std::string toParquetName(const std::string& file) {
        std::string stem = file;
        auto endsWith = [&](const std::string& s, const std::string& suffix) {
            return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
        };
        if (endsWith(stem, ".gz")) {
            stem.resize(stem.size() - 3);
        }
        for (const char* ext : {".facts", ".csv", ".tsv", ".txt"}) {
            if (endsWith(stem, ext)) {
                stem.resize(stem.size() - std::string(ext).size());
                return stem + ".parquet";
            }
        }
        if (endsWith(stem, ".parquet")) {
            return stem;
        }
        return file + ".parquet";
    }

private:
    static std::string readEnv(const char* specific, const char* general) {
        const char* v = std::getenv(specific);
        if (v == nullptr || *v == '\0') {
            v = std::getenv(general);
        }
        return (v == nullptr || *v == '\0') ? std::string() : normalise(v);
    }

    static std::string get(const Directives& d, const std::string& key, const std::string& def) {
        auto it = d.find(key);
        return it == d.end() ? def : it->second;
    }

    static std::string path(const std::string& dir, const std::string& file) {
        if (!file.empty() && file.front() == '/') {
            return file;
        }
        return dir + "/" + file;
    }

    static bool exists(const std::string& p) {
        std::error_code ec;
        return std::filesystem::exists(p, ec);
    }
};

}  // namespace souffle
