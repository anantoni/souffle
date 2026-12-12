/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2021, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file ReadStreamCSV.h
 *
 ***********************************************************************/

#pragma once

#include "souffle/RamTypes.h"
#include "souffle/RecordTable.h"
#include "souffle/SymbolTable.h"
#include "souffle/io/ReadStream.h"
#include "souffle/utility/ContainerUtil.h"
#include "souffle/utility/FileUtil.h"
#include "souffle/utility/StringUtil.h"

#ifdef USE_LIBZ
#include "souffle/io/gzfstream.h"
#else
#include <fstream>
#endif

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#ifdef __linux__
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace souffle {

class ReadStreamCSV : public ReadStream {
public:
    ReadStreamCSV(std::istream& file, const std::map<std::string, std::string>& rwOperation,
            SymbolTable& symbolTable, RecordTable& recordTable)
            : ReadStream(rwOperation, symbolTable, recordTable),
              rfc4180(getOr(rwOperation, "rfc4180", "false") == std::string("true")),
              delimiter(getOr(rwOperation, "delimiter", (rfc4180 ? "," : "\t"))), file(file), lineNumber(0),
              inputMap(getInputColumnMap(rwOperation, static_cast<unsigned int>(arity))) {
        if (rfc4180 && delimiter.find('"') != std::string::npos) {
            std::stringstream errorMessage;
            errorMessage << "CSV delimiter cannot contain '\"' character when rfc4180 is enabled.";
            throw std::invalid_argument(errorMessage.str());
        }

        while (inputMap.size() < arity) {
            int size = static_cast<int>(inputMap.size());
            inputMap[size] = size;
        }
        for (const auto& [column, target] : inputMap) {
            if (column >= 0) {
                if (columnTarget.size() <= static_cast<std::size_t>(column)) {
                    columnTarget.resize(static_cast<std::size_t>(column) + 1, -1);
                }
                columnTarget[static_cast<std::size_t>(column)] = target;
            }
        }
        initNumericFastPath();
    }

protected:
    bool readNextLine(std::string& line, bool& isCRLF) {
        if (!getline(file, line)) {
            return false;
        }
        // Handle Windows line endings on non-Windows systems
        isCRLF = !line.empty() && line.back() == '\r';
        if (isCRLF) {
            line.pop_back();
        }
        ++lineNumber;
        return true;
    }

    /**
     * Read and return the next tuple.
     *
     * Returns nullptr if no tuple was readable.
     * @return
     */
    Own<RamDomain[]> readNextTuple() override {
        if (file.eof()) {
            return nullptr;
        }
        std::string line;
        Own<RamDomain[]> tuple = mk<RamDomain[]>(typeAttributes.size());
        bool wasCRLF = false;
        if (!readNextLine(line, wasCRLF)) {
            return nullptr;
        }

        std::size_t start = 0;
        std::size_t columnsFilled = 0;
        for (uint32_t column = 0; columnsFilled < arity; column++) {
            std::size_t charactersRead = 0;
            std::string element = nextElement(line, start, wasCRLF);
            if (inputMap.count(column) == 0) {
                continue;
            }
            ++columnsFilled;

            try {
                auto&& ty = typeAttributes.at(inputMap[column]);
                switch (ty[0]) {
                    case 's': {
                        tuple[inputMap[column]] = symbolTable.encode(element);
                        charactersRead = element.size();
                        break;
                    }
                    case 'r': {
                        tuple[inputMap[column]] = readRecord(element, ty, 0, &charactersRead);
                        break;
                    }
                    case '+': {
                        tuple[inputMap[column]] = readADT(element, ty, 0, &charactersRead);
                        break;
                    }
                    case 'i': {
                        tuple[inputMap[column]] = RamSignedFromString(element, &charactersRead);
                        break;
                    }
                    case 'u': {
                        tuple[inputMap[column]] = ramBitCast(readRamUnsigned(element, charactersRead));
                        break;
                    }
                    case 'f': {
                        tuple[inputMap[column]] = ramBitCast(RamFloatFromString(element, &charactersRead));
                        break;
                    }
                    default: fatal("invalid type attribute: `%c`", ty[0]);
                }
                // Check if everything was read.
                if (charactersRead != element.size()) {
                    throw std::invalid_argument(
                            "Expected: " + delimiter + " or \\n. Got: " + element[charactersRead]);
                }
            } catch (...) {
                std::stringstream errorMessage;
                errorMessage << "Error converting <" + element + "> in column " << column + 1 << " in line "
                             << lineNumber << "; ";
                throw std::invalid_argument(errorMessage.str());
            }
        }

        return tuple;
    }

    /**
     * Read an unsigned element. Possible bases are 2, 10, 16
     * Base is indicated by the first two chars.
     */
    RamUnsigned readRamUnsigned(const std::string& element, std::size_t& charactersRead) {
        // Sanity check
        assert(element.size() > 0);

        RamSigned value = 0;

        // Check prefix and parse the input.
        if (isPrefix("0b", element)) {
            value = RamUnsignedFromString(element, &charactersRead, 2);
        } else if (isPrefix("0x", element)) {
            value = RamUnsignedFromString(element, &charactersRead, 16);
        } else {
            value = RamUnsignedFromString(element, &charactersRead);
        }
        return value;
    }

    /** Bytes read per block when parsing in parallel (--io-jobs > 1). */
    static constexpr std::size_t BLOCK_BYTES = 4 << 20;

    /**
     * Read the next block of whole lines from the stream (on the reading thread).
     * Only used without rfc4180, where a line is always a record.
     */
    bool nextLinesBlock(Block& block) {
        std::string& text = block.text;
        text.swap(carry);
        carry.clear();
        while (!file.eof() && file.good()) {
            const std::size_t old = text.size();
            text.resize(old + BLOCK_BYTES);
            file.read(&text[old], static_cast<std::streamsize>(BLOCK_BYTES));
            text.resize(old + static_cast<std::size_t>(file.gcount()));
            const std::size_t lastNewline = text.rfind('\n');
            if (lastNewline != std::string::npos && lastNewline >= old) {
                carry.assign(text, lastNewline + 1, std::string::npos);
                text.resize(lastNewline + 1);
                break;
            }
            if (lastNewline != std::string::npos && file.eof()) {
                break;
            }
        }
        if (text.empty()) {
            return false;
        }
        block.firstLine = lineNumber + 1;
        std::size_t lines = static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n'));
        if (text.back() != '\n') {
            ++lines;  // last line without newline
        }
        lineNumber += lines;
        return true;
    }

    /**
     * Parse the lines of a block into tuples, like readNextTuple() (no rfc4180). The input is
     * [block.raw, block.raw + rawSize) if set, else block.text. Rows go straight to their final
     * storage (rowsOut(): the caller's rowStorage, or block.data): one row per line start.
     */
    void parseLinesBlock(Block& block) const {
        auto* self = const_cast<ReadStreamCSV*>(this);
        const std::size_t width = typeAttributes.size();
        const char* base = block.raw != nullptr ? block.raw : block.text.data();
        const std::size_t size = block.raw != nullptr ? block.rawSize : block.text.size();
        std::size_t lines = static_cast<std::size_t>(std::count(base, base + size, '\n'));
        if (size > 0 && base[size - 1] != '\n') {
            ++lines;  // last line without newline
        }
        RamDomain* out = rowsOut(block, lines, width);
        std::size_t pos = 0;
        std::size_t lineNo = block.firstLine;
        std::size_t rows = 0;
        std::string element;  // reused for the values of all lines (no allocation per value)
        const bool numeric = !numericKinds.empty();
        while (pos < size) {
            const void* nl = std::memchr(base + pos, '\n', size - pos);
            const std::size_t end =
                    nl != nullptr ? static_cast<std::size_t>(static_cast<const char*>(nl) - base) : size;
            std::size_t stop = end;
            if (stop > pos && base[stop - 1] == '\r') {
                --stop;
            }
            RamDomain* row = out + rows * width;
            // all columns numbers: parse in place (parseLine() on any doubt)
            if (!numeric || !parseNumericLine(base + pos, base + stop, row)) {
                self->parseLine(std::string_view(base + pos, stop - pos), row, lineNo, element);
            }
            pos = end + 1;
            ++rows;
            ++lineNo;
        }
        block.rows = rows;
        if (!block.direct) {
            block.data.resize(rows * width);
        }
        std::string().swap(block.text);
        block.raw = nullptr;
        block.rawSize = 0;
    }

    /**
     * Parse one line (no rfc4180) into `tuple`; like readNextTuple() for line number `lineNo`.
     * `element` is scratch space for the text of one value.
     */
    void parseLine(std::string_view line, RamDomain* tuple, std::size_t lineNo, std::string& element) {
        std::size_t start = 0;
        std::size_t columnsFilled = 0;
        for (uint32_t column = 0; columnsFilled < arity; column++) {
            std::size_t charactersRead = 0;
            nextPlainElement(line, start, lineNo, element);
            const int target = column < columnTarget.size() ? columnTarget[column] : -1;
            if (target < 0) {
                continue;
            }
            ++columnsFilled;
            try {
                auto&& ty = typeAttributes.at(target);
                switch (ty[0]) {
                    case 's': {
                        tuple[target] = symbolTable.encode(element);
                        charactersRead = element.size();
                        break;
                    }
                    case 'r': {
                        tuple[target] = readRecord(element, ty, 0, &charactersRead);
                        break;
                    }
                    case '+': {
                        tuple[target] = readADT(element, ty, 0, &charactersRead);
                        break;
                    }
                    case 'i': {
                        tuple[target] = RamSignedFromString(element, &charactersRead);
                        break;
                    }
                    case 'u': {
                        tuple[target] = ramBitCast(readRamUnsigned(element, charactersRead));
                        break;
                    }
                    case 'f': {
                        tuple[target] = ramBitCast(RamFloatFromString(element, &charactersRead));
                        break;
                    }
                    default: fatal("invalid type attribute: `%c`", ty[0]);
                }
                // Check if everything was read.
                if (charactersRead != element.size()) {
                    throw std::invalid_argument(
                            "Expected: " + delimiter + " or \\n. Got: " + element[charactersRead]);
                }
            } catch (...) {
                std::stringstream errorMessage;
                errorMessage << "Error converting <" + element + "> in column " << column + 1 << " in line "
                             << lineNo << "; ";
                throw std::invalid_argument(errorMessage.str());
            }
        }
    }

    /** nextElement() without rfc4180 into `element`, reporting errors for line `lineNo`. */
    void nextPlainElement(
            std::string_view line, std::size_t& start, std::size_t lineNo, std::string& element) const {
        const std::string_view delim(delimiter);
        std::size_t end = start;
        // Handle record/tuple delimiter coincidence.
        if (delimiter.find(',') != std::string::npos) {
            int record_parens = 0;
            std::size_t next_delimiter = line.find(delim, start);
            // Find first delimiter after the record.
            while (end < std::min(next_delimiter, line.length()) || record_parens != 0) {
                // Track the number of parenthesis.
                if (line[end] == '[') {
                    ++record_parens;
                } else if (line[end] == ']') {
                    --record_parens;
                }
                // Check for unbalanced parenthesis.
                if (record_parens < 0) {
                    break;
                };
                ++end;
                // Find a next delimiter if the old one is invalid.
                // But only if inside the unbalance parenthesis.
                if (end == next_delimiter && record_parens != 0) {
                    next_delimiter = line.find(delim, end);
                }
            }
            // Handle the end-of-the-line case where parenthesis are unbalanced.
            if (record_parens != 0) {
                std::stringstream errorMessage;
                errorMessage << "Unbalanced record parenthesis in line " << lineNo << "; ";
                throw std::invalid_argument(errorMessage.str());
            }
        } else if (delim.size() == 1) {
            const std::size_t rest = start < line.length() ? line.length() - start : 0;
            const void* d = rest > 0 ? std::memchr(line.data() + start, delim[0], rest) : nullptr;
            end = d != nullptr ? static_cast<std::size_t>(static_cast<const char*>(d) - line.data())
                               : line.length();
        } else {
            end = std::min(line.find(delim, start), line.length());
        }
        // Check for missing value.
        if (start > end) {
            std::stringstream errorMessage;
            errorMessage << "Values missing in line " << lineNo << "; ";
            throw std::invalid_argument(errorMessage.str());
        }
        element.assign(line.data() + start, end - start);
        start = end + delimiter.size();
    }

    /**
     * Fast path of parseLinesBlock() for relations whose columns are all numbers ('i' or 'u'),
     * read in order from the first columns of the file with a one-character delimiter that is
     * not a digit or '-'. numericKinds[c] is the type letter of column c; empty: no fast path.
     */
    void initNumericFastPath() {
        numericKinds.clear();
        if (rfc4180 || delimiter.size() != 1 || arity == 0 || delimiter[0] == '-' ||
                (delimiter[0] >= '0' && delimiter[0] <= '9')) {
            return;
        }
        std::vector<char> kinds;
        for (std::size_t c = 0; c < arity; c++) {
            auto it = inputMap.find(static_cast<int>(c));
            if (it == inputMap.end() || it->second != static_cast<int>(c) || c >= typeAttributes.size()) {
                return;
            }
            const std::string& ty = typeAttributes[c];
            if (ty.empty() || (ty[0] != 'i' && ty[0] != 'u')) {
                return;
            }
            kinds.push_back(ty[0]);
        }
        numericKinds = std::move(kinds);
    }

    /**
     * Parse one line [p, e) of plain decimal numbers into `tuple`. Takes only input that
     * parseLine() reads to the same values: per column an optional '-' (signed columns only)
     * and 1..18 digits, columns separated by the delimiter, and after the last column either
     * the end of the line or the delimiter (the rest is ignored, as in parseLine()). Returns
     * false for anything else; parseLine() then gives the value or the error message.
     */
    bool parseNumericLine(const char* p, const char* e, RamDomain* tuple) const {
        const char d = delimiter[0];
        const std::size_t n = numericKinds.size();
        for (std::size_t c = 0; c < n; c++) {
            if (c > 0) {
                if (p == e || *p != d) {
                    return false;
                }
                ++p;
            }
            const bool isSigned = numericKinds[c] == 'i';
            bool neg = false;
            if (isSigned && p != e && *p == '-') {
                neg = true;
                ++p;
            }
            const char* s = p;
            std::uint64_t v = 0;
            while (p != e && static_cast<unsigned>(*p - '0') < 10u && p - s < 19) {
                v = v * 10 + static_cast<unsigned>(*p - '0');
                ++p;
            }
            if (p == s || p - s > 18) {
                return false;
            }
            if (isSigned) {
                const std::int64_t sv = neg ? -static_cast<std::int64_t>(v) : static_cast<std::int64_t>(v);
                if (sv < static_cast<std::int64_t>(std::numeric_limits<RamSigned>::min()) ||
                        sv > static_cast<std::int64_t>(std::numeric_limits<RamSigned>::max())) {
                    return false;
                }
                tuple[c] = static_cast<RamDomain>(sv);
            } else {
                if (v > static_cast<std::uint64_t>(std::numeric_limits<RamUnsigned>::max())) {
                    return false;
                }
                tuple[c] = ramBitCast(static_cast<RamUnsigned>(v));
            }
        }
        return p == e || *p == d;
    }

    /** See initNumericFastPath(). */
    std::vector<char> numericKinds;

    /** columnTarget[c]: the attribute that file column c fills (inputMap), -1 for none. */
    std::vector<int> columnTarget;

    /** Input not yet returned by nextLinesBlock() (an incomplete last line). */
    std::string carry;

    std::string nextElement(std::string& line, std::size_t& start, bool& wasCRLF) {
        std::string element;

        if (rfc4180) {
            if (line[start] == '"') {
                // quoted field
                std::size_t end = line.length();
                std::size_t pos = start + 1;
                bool foundEndQuote = false;
                while (!foundEndQuote) {
                    if (pos == end) {
                        bool newWasCRLF = false;
                        if (!readNextLine(line, newWasCRLF)) {
                            break;
                        }
                        // account for \r\n or \n that we had previously
                        // read and thrown out.
                        // since we're in a quote, we should restore
                        // what the user provided
                        if (wasCRLF) {
                            element.push_back('\r');
                        }
                        element.push_back('\n');

                        // remember if we just read a CRLF sequence
                        wasCRLF = newWasCRLF;

                        // start over
                        pos = 0;
                        end = line.length();
                    }
                    if (pos == end) {
                        // this means we've got a blank line and we need to read
                        // more
                        continue;
                    }

                    char c = line[pos++];
                    if (c == '"' && (pos < end) && line[pos] == '"') {
                        // two double-quote => one double-quote
                        element.push_back('"');
                        ++pos;
                    } else if (c == '"') {
                        foundEndQuote = true;
                    } else {
                        element.push_back(c);
                    }
                }

                if (!foundEndQuote) {
                    // missing closing quote
                    std::stringstream errorMessage;
                    errorMessage << "Unbalanced field quote in line " << lineNumber << "; ";
                    throw std::invalid_argument(errorMessage.str());
                }

                // field must be immediately followed by delimiter or end of line
                if (pos != line.length()) {
                    std::size_t nextDelimiter = line.find(delimiter, pos);
                    if (nextDelimiter != pos) {
                        std::stringstream errorMessage;
                        errorMessage << "Separator expected immediately after quoted field in line "
                                     << lineNumber << "; ";
                        throw std::invalid_argument(errorMessage.str());
                    }
                }

                start = pos + delimiter.size();
                return element;
            } else {
                // non-quoted field, span until next delimiter or end of line
                const std::size_t end = std::min(line.find(delimiter, start), line.length());
                element = line.substr(start, end - start);
                start = end + delimiter.size();

                return element;
            }
        }

        std::size_t end = start;
        // Handle record/tuple delimiter coincidence.
        if (delimiter.find(',') != std::string::npos) {
            int record_parens = 0;
            std::size_t next_delimiter = line.find(delimiter, start);

            // Find first delimiter after the record.
            while (end < std::min(next_delimiter, line.length()) || record_parens != 0) {
                // Track the number of parenthesis.
                if (line[end] == '[') {
                    ++record_parens;
                } else if (line[end] == ']') {
                    --record_parens;
                }

                // Check for unbalanced parenthesis.
                if (record_parens < 0) {
                    break;
                };

                ++end;

                // Find a next delimiter if the old one is invalid.
                // But only if inside the unbalance parenthesis.
                if (end == next_delimiter && record_parens != 0) {
                    next_delimiter = line.find(delimiter, end);
                }
            }

            // Handle the end-of-the-line case where parenthesis are unbalanced.
            if (record_parens != 0) {
                std::stringstream errorMessage;
                errorMessage << "Unbalanced record parenthesis in line " << lineNumber << "; ";
                throw std::invalid_argument(errorMessage.str());
            }
        } else {
            end = std::min(line.find(delimiter, start), line.length());
        }

        // Check for missing value.
        if (start > end) {
            std::stringstream errorMessage;
            errorMessage << "Values missing in line " << lineNumber << "; ";
            throw std::invalid_argument(errorMessage.str());
        }

        element = line.substr(start, end - start);
        start = end + delimiter.size();

        return element;
    }

    std::map<int, int> getInputColumnMap(
            const std::map<std::string, std::string>& rwOperation, const unsigned arity_) const {
        std::string columnString = getOr(rwOperation, "columns", "");
        std::map<int, int> inputColumnMap;

        if (!columnString.empty()) {
            std::istringstream iss(columnString);
            std::string mapping;
            int index = 0;
            while (std::getline(iss, mapping, ':')) {
                inputColumnMap[stoi(mapping)] = index++;
            }
            if (inputColumnMap.size() < arity_) {
                throw std::invalid_argument("Invalid column set was given: <" + columnString + ">");
            }
        } else {
            while (inputColumnMap.size() < arity_) {
                int size = static_cast<int>(inputColumnMap.size());
                inputColumnMap[size] = size;
            }
        }
        return inputColumnMap;
    }

    const bool rfc4180;
    const std::string delimiter;
    std::istream& file;
    std::size_t lineNumber;
    std::map<int, int> inputMap;
};

class ReadFileCSV : public ReadStreamCSV {
public:
    ReadFileCSV(const std::map<std::string, std::string>& rwOperation, SymbolTable& symbolTable,
            RecordTable& recordTable)
            : ReadStreamCSV(fileHandle, rwOperation, symbolTable, recordTable),
              baseName(souffle::baseName(getFileName(rwOperation))),
              fileHandle(getFileName(rwOperation), std::ios::in | std::ios::binary) {
        if (!fileHandle.is_open()) {
            // suppress error message in case file cannot be open when flag -w is set
            if (getOr(rwOperation, "no-warn", "false") != "true") {
                throw std::invalid_argument("Cannot open fact file " + baseName + "\n");
            }
        }
        // Strip headers if we're using them
        const bool headers = getOr(rwOperation, "headers", "false") == "true";
        if (headers) {
            std::string line;
            getline(file, line);
        }
        if (!headers && fileHandle.is_open()) {
            openRanges(getFileName(rwOperation));
        }
    }

    /**
     * Read and return the next tuple.
     *
     * Returns nullptr if no tuple was readable.
     * @return
     */
    Own<RamDomain[]> readNextTuple() override {
        try {
            return ReadStreamCSV::readNextTuple();
        } catch (std::exception& e) {
            std::stringstream errorMessage;
            errorMessage << e.what();
            errorMessage << "cannot parse fact file " << baseName << "!\n";
            throw std::invalid_argument(errorMessage.str());
        }
    }

    ~ReadFileCSV() override {
#ifdef __linux__
        if (rangeFd >= 0) {
            ::close(rangeFd);
        }
#endif
    }

protected:
    bool supportsBlocks() const override {
        // with rfc4180 a quoted field may span lines, so lines cannot be parsed independently
        return !rfc4180;
    }

    bool nextBlock(Block& block) override {
        if (rangeFd >= 0) {
            // range mode: the block is a byte range; its task reads and parses it (readRange())
            if (rangeNext >= rangeSize) {
                return false;
            }
            const std::size_t len = std::min<std::size_t>(BLOCK_BYTES, rangeSize - rangeNext);
            block.payload = std::make_shared<std::pair<std::size_t, std::size_t>>(rangeNext, len);
            rangeNext += len;
            return true;
        }
        return nextLinesBlock(block);
    }

    void parseBlock(Block& block) const override {
        std::size_t textStart = 0;
        if (rangeFd >= 0 && block.payload) {
            const auto range = *std::static_pointer_cast<std::pair<std::size_t, std::size_t>>(block.payload);
            textStart = readRange(range.first, range.second, block);
            block.firstLine = 0;  // not known yet: counted only for an error message
        }
        try {
            parseLinesBlock(block);
        } catch (std::exception& e) {
            if (rangeFd >= 0 && block.payload) {
                // the same error again, now with the line numbers of the file
                const auto range = *std::static_pointer_cast<std::pair<std::size_t, std::size_t>>(block.payload);
                readRange(range.first, range.second, block);
                block.firstLine = countLinesBefore(textStart) + 1;
                block.data.clear();
                block.rows = 0;
                try {
                    parseLinesBlock(block);
                } catch (std::exception& e2) {
                    std::stringstream errorMessage;
                    errorMessage << e2.what();
                    errorMessage << "cannot parse fact file " << baseName << "!\n";
                    throw std::invalid_argument(errorMessage.str());
                }
            }
            std::stringstream errorMessage;
            errorMessage << e.what();
            errorMessage << "cannot parse fact file " << baseName << "!\n";
            throw std::invalid_argument(errorMessage.str());
        }
    }

    /**
     * Range mode (default for plain, uncompressed fact files without headers; SOUFFLE_IO_PREAD=0
     * turns it off): the reading thread only cuts the file into byte ranges, and the block tasks
     * read their ranges themselves (pread) in parallel. A block holds the lines that start in its
     * range. Line numbers are counted only when a block has a parse error.
     */
    void openRanges(const std::string& name) {
#ifdef __linux__
        const char* env = std::getenv("SOUFFLE_IO_PREAD");
        if ((env != nullptr && std::string(env) == "0") || rfc4180) {
            return;
        }
        const int fd = ::open(name.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            return;
        }
        struct stat st;
        unsigned char magic[2] = {0, 0};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
                (::pread(fd, magic, 2, 0) == 2 && magic[0] == 0x1f && magic[1] == 0x8b)) {
            ::close(fd);  // not a regular file, or gzip: read through the stream
            return;
        }
        rangeFd = fd;
        rangeSize = static_cast<std::size_t>(st.st_size);
        rangeNext = 0;
#else
        (void)name;
#endif
    }

    /** pread exactly [off, off+len) into buf (shorter at end of file); returns bytes read. */
    std::size_t preadAll(char* buf, std::size_t off, std::size_t len) const {
        std::size_t got = 0;
#ifdef __linux__
        while (got < len) {
            const ssize_t r = ::pread(rangeFd, buf + got, len - got, static_cast<off_t>(off + got));
            if (r < 0) {
                if (errno == EINTR) {
                    continue;
                }
                throw std::runtime_error("Cannot read fact file " + baseName + "\n");
            }
            if (r == 0) {
                break;
            }
            got += static_cast<std::size_t>(r);
        }
#else
        (void)buf;
        (void)off;
        (void)len;
#endif
        return got;
    }

    /**
     * Read buffer of one IO thread, reused by all its blocks: fresh memory for every 4 MB block
     * cost page faults in pread (kernel time) and allocator purges.
     */
    struct RangeBuffer {
        std::unique_ptr<char[]> data;
        std::size_t cap = 0;
        void reserve(std::size_t n, std::size_t keep) {
            if (n > cap) {
                std::unique_ptr<char[]> bigger(new char[n]);
                if (keep > 0) {
                    std::memcpy(bigger.get(), data.get(), keep);
                }
                data = std::move(bigger);
                cap = n;
            }
        }
    };
    static RangeBuffer& rangeBuffer() {
        static thread_local RangeBuffer buffer;
        return buffer;
    }

    /**
     * Read the lines that start in [off, off+len) into this thread's range buffer and point
     * [block.raw, block.raw + rawSize) at them: from the first line start at or after off (off
     * itself if off is 0 or follows a newline) through the newline that ends the last such
     * line. The buffer is reused (not zero-filled) and the text is not moved to its start; it
     * stays valid until this thread reads its next range. Returns the file offset of the first byte.
     */
    std::size_t readRange(std::size_t off, std::size_t len, Block& block) const {
        const std::size_t lead = off > 0 ? 1 : 0;
        constexpr std::size_t TAIL = 64 << 10;
        RangeBuffer& rb = rangeBuffer();
        rb.reserve(lead + len + TAIL, 0);
        char* buf = rb.data.get();
        std::size_t have = preadAll(buf, off - lead, lead + len + TAIL);
        block.raw = nullptr;
        block.rawSize = 0;
        // start: skip the line that began before off
        std::size_t start = 0;
        if (lead == 1 && have > 0 && buf[0] != '\n') {
            const void* nl = std::memchr(buf, '\n', std::min(have, lead + len));
            start = nl != nullptr ? static_cast<std::size_t>(static_cast<const char*>(nl) - buf) + 1
                                  : lead + len;  // no line starts in this range
        } else {
            start = lead;
        }
        if (start >= lead + len || start >= have) {
            return off + len;
        }
        // end: the newline at or after the last byte of the range (or end of file)
        std::size_t scan = lead + len - 1;
        while (true) {
            if (scan < have) {
                const void* nl = std::memchr(buf + scan, '\n', have - scan);
                if (nl != nullptr) {
                    have = static_cast<std::size_t>(static_cast<const char*>(nl) - buf) + 1;
                    break;
                }
                scan = have;
            }
            // line continues beyond what was read: read more
            if (have + TAIL > rb.cap) {
                rb.reserve(std::max(have + TAIL, 2 * rb.cap), have);
                buf = rb.data.get();
            }
            const std::size_t more = preadAll(buf + have, off - lead + have, TAIL);
            if (more == 0) {
                break;  // end of file
            }
            have += more;
        }
        block.raw = buf + start;
        block.rawSize = have - start;
        return off - lead + start;
    }

    /** Lines before file offset `off` (for error messages of range mode). */
    std::size_t countLinesBefore(std::size_t off) const {
        std::string buf(1 << 20, '\0');
        std::size_t lines = 0;
        for (std::size_t pos = 0; pos < off;) {
            const std::size_t got = preadAll(&buf[0], pos, std::min(buf.size(), off - pos));
            if (got == 0) {
                break;
            }
            lines += static_cast<std::size_t>(std::count(buf.begin(), buf.begin() + got, '\n'));
            pos += got;
        }
        return lines;
    }

    int rangeFd = -1;
    std::size_t rangeSize = 0;
    std::size_t rangeNext = 0;

    /**
     * Return given filename or construct from relation name.
     * Default name is [configured path]/[relation name].facts
     *
     * @param rwOperation map of IO configuration options
     * @return input filename
     */
    static std::string getFileName(const std::map<std::string, std::string>& rwOperation) {
        auto name = getOr(rwOperation, "filename", rwOperation.at("name") + ".facts");
        if (!isAbsolute(name)) {
            name = getOr(rwOperation, "fact-dir", ".") + pathSeparator + name;
        }
        return name;
    }

    std::string baseName;
#ifdef USE_LIBZ
    gzfstream::igzfstream fileHandle;
#else
    std::ifstream fileHandle;
#endif
};

class ReadCinCSVFactory : public ReadStreamFactory {
public:
    Own<ReadStream> getReader(const std::map<std::string, std::string>& rwOperation, SymbolTable& symbolTable,
            RecordTable& recordTable) override {
        return mk<ReadStreamCSV>(std::cin, rwOperation, symbolTable, recordTable);
    }

    const std::string& getName() const override {
        static const std::string name = "stdin";
        return name;
    }
    ~ReadCinCSVFactory() override = default;
};

class ReadFileCSVFactory : public ReadStreamFactory {
public:
    Own<ReadStream> getReader(const std::map<std::string, std::string>& rwOperation, SymbolTable& symbolTable,
            RecordTable& recordTable) override {
        return mk<ReadFileCSV>(rwOperation, symbolTable, recordTable);
    }

    const std::string& getName() const override {
        static const std::string name = "file";
        return name;
    }

    ~ReadFileCSVFactory() override = default;
};

} /* namespace souffle */
