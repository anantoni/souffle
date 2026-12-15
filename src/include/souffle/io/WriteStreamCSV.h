/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2021, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file WriteStreamCSV.h
 *
 ***********************************************************************/

#pragma once

#include "souffle/RamTypes.h"
#include "souffle/RecordTable.h"
#include "souffle/SymbolTable.h"
#include "souffle/io/WriteStream.h"
#include "souffle/utility/ContainerUtil.h"
#include "souffle/utility/MiscUtil.h"
#include "souffle/utility/ParallelUtil.h"
#include <atomic>
#ifdef USE_LIBZ
#include "souffle/io/gzfstream.h"
#endif

#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <type_traits>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <map>
#include <ostream>
#include <string>
#include <vector>
#ifdef __linux__
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <fcntl.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace souffle {

class WriteStreamCSV : public WriteStream {
protected:
    WriteStreamCSV(const std::map<std::string, std::string>& rwOperation, const SymbolTable& symbolTable,
            const RecordTable& recordTable)
            : WriteStream(rwOperation, symbolTable, recordTable),
              rfc4180(getOr(rwOperation, "rfc4180", "false") == std::string("true")),
              delimiter(getOr(rwOperation, "delimiter", (rfc4180 ? "," : "\t"))) {
        if (rfc4180 && delimiter.find('"') != std::string::npos) {
            std::stringstream errorMessage;
            errorMessage << "CSV delimiter cannot contain '\"' character when rfc4180 is enabled.";
            throw std::invalid_argument(errorMessage.str());
        }
        buildFastFormat();
    };

    const bool rfc4180;

    const std::string delimiter;

    /**
     * Fast block formatter: the column types resolved once into a small tree of
     * nodes, values appended to a string without iostreams. Produces exactly the
     * text of writeNextTupleCSV(). Used for integer, unsigned, symbol and record
     * columns without rfc4180 quoting; anything else (floats, ADTs, rfc4180) keeps
     * the iostream path. SOUFFLE_IO_FAST_FORMAT=0 turns it off.
     */
    struct FastNode {
        char kind = 0;           // 'i', 'u', 's' or 'r'
        std::size_t arity = 0;   // records: number of fields
        std::vector<int> elems;  // records: node of each field
    };
    std::vector<FastNode> fastNodes;
    std::vector<int> fastCols;  // node of each column
    bool fastFormat = false;
    // largest average bytes per row of a block formatted so far (0: none yet)
    mutable std::atomic<std::size_t> rowBytes{0};

    /**
     * Text reserved for a block: rowBytes (plus 1/16) per row, once a block has been
     * formatted; 16 characters per value before that. SOUFFLE_IO_FORMAT_RESERVE=fixed: always
     * 16 characters per value (old behaviour; rows of long symbols then grow the text by
     * doubling, so up to half of it stays unused).
     */
    static bool adaptiveReserve() {
        static const bool enabled = []() {
            const char* v = std::getenv("SOUFFLE_IO_FORMAT_RESERVE");
            return v == nullptr || std::string(v) != "fixed";
        }();
        return enabled;
    }

    static bool fastFormatEnabled() {
        static const bool enabled = []() {
            const char* v = std::getenv("SOUFFLE_IO_FAST_FORMAT");
            return v == nullptr || std::string(v) != "0";
        }();
        return enabled;
    }

    /** Node for a type attribute; -1 if the fast formatter does not handle it. */
    int fastNodeOf(const std::string& type, std::map<std::string, int>& records) {
        if (type.empty()) {
            return -1;
        }
        const char kind = type[0];
        if (kind == 'i' || kind == 'u' || kind == 's') {
            fastNodes.push_back(FastNode{kind, 0, {}});
            return static_cast<int>(fastNodes.size()) - 1;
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
        fastNodes.push_back(FastNode{'r', fieldTypes.size(), {}});
        const int id = static_cast<int>(fastNodes.size()) - 1;
        records[type] = id;
        std::vector<int> elems;
        for (const auto& fieldType : fieldTypes) {
            const int e = fastNodeOf(fieldType.string_value(), records);
            if (e < 0) {
                return -1;
            }
            elems.push_back(e);
        }
        fastNodes[id].elems = std::move(elems);
        return id;
    }

    void buildFastFormat() {
        if (rfc4180 || arity == 0 || typeAttributes.size() < arity) {
            return;
        }
        std::map<std::string, int> records;
        for (std::size_t col = 0; col < arity; ++col) {
            const int node = fastNodeOf(typeAttributes[col], records);
            if (node < 0) {
                fastNodes.clear();
                fastCols.clear();
                return;
            }
            fastCols.push_back(node);
        }
        fastFormat = true;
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

    void appendFast(std::string& out, int node, RamDomain value) const {
        const FastNode& n = fastNodes[static_cast<std::size_t>(node)];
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
                    appendFast(out, n.elems[i], fields[i]);
                }
                out.push_back(']');
            }
        }
    }

    void formatBlockFast(Block& block) const {
        std::string out;
        const std::size_t seen = adaptiveReserve() ? rowBytes.load(std::memory_order_relaxed) : 0;
        out.reserve(block.rows * (seen > 0 ? seen + seen / 16 + 1 : 16 * arity + 1));
        const RamDomain* row = block.data.data();
        for (std::size_t i = 0; i < block.rows; ++i, row += arity) {
            appendFast(out, fastCols[0], row[0]);
            for (std::size_t col = 1; col < arity; ++col) {
                out.append(delimiter);
                appendFast(out, fastCols[col], row[col]);
            }
            out.push_back('\n');
        }
        if (block.rows > 0) {
            const std::size_t perRow = (out.size() + block.rows - 1) / block.rows;
            std::size_t cur = rowBytes.load(std::memory_order_relaxed);
            while (perRow > cur && !rowBytes.compare_exchange_weak(cur, perRow, std::memory_order_relaxed)) {
            }
        }
        block.text = std::move(out);
        std::vector<RamDomain>().swap(block.data);
    }

    void writeNextTupleCSV(std::ostream& destination, const RamDomain* tuple) {
        writeNextTupleElement(destination, typeAttributes.at(0), tuple[0]);

        for (std::size_t col = 1; col < arity; ++col) {
            destination << delimiter;
            writeNextTupleElement(destination, typeAttributes.at(col), tuple[col]);
        }

        destination << "\n";
    }

    virtual void outputSymbol(std::ostream& destination, const std::string& value) {
        outputSymbol(destination, value, false);
    }

    /** Format a block of tuples into block.text exactly as writeNextTupleCSV() would write them. */
    void formatBlockCSV(Block& block) const {
        if (fastFormat && fastFormatEnabled()) {
            formatBlockFast(block);
            return;
        }
        std::ostringstream out;
        out << std::setprecision(std::numeric_limits<RamFloat>::max_digits10);
        // writeNextTupleCSV() only reads the stream's settings and the (thread-safe) tables
        auto* self = const_cast<WriteStreamCSV*>(this);
        for (std::size_t i = 0; i < block.rows; ++i) {
            self->writeNextTupleCSV(out, block.data.data() + i * arity);
        }
        block.text = out.str();
        std::vector<RamDomain>().swap(block.data);
    }

    void outputSymbol(std::ostream& destination, const std::string& value, bool fieldValue) {
        if (rfc4180) {
            if (!fieldValue) {
                destination << '"';
            }
            destination << '"';

            const std::size_t end = value.length();
            for (std::size_t pos = 0; pos < end; ++pos) {
                char ch = value[pos];
                if (ch == '"') {
                    destination << '\\';
                    destination << '"';
                }
                destination << ch;
            }

            if (!fieldValue) {
                destination << '"';
            }
            destination << '"';
        } else {
            destination << value;
        }
    }

    void writeNextTupleElement(std::ostream& destination, const std::string& type, RamDomain value) {
        switch (type[0]) {
            case 's': outputSymbol(destination, symbolTable.decode(value), true); break;
            case 'i': destination << value; break;
            case 'u': destination << ramBitCast<RamUnsigned>(value); break;
            case 'f': destination << ramBitCast<RamFloat>(value); break;
            case 'r':
                if (rfc4180) {
                    destination << '"';
                }
                outputRecord(destination, value, type);
                if (rfc4180) {
                    destination << '"';
                }
                break;
            case '+':
                if (rfc4180) {
                    destination << '"';
                }
                outputADT(destination, value, type);
                if (rfc4180) {
                    destination << '"';
                }
                break;
            default: fatal("unsupported type attribute: `%c`", type[0]);
        }
    }
};


/**
 * Throw the error of a failed write to `path`: a full disk or an I/O error must not leave a
 * short output file behind an exit code of 0.
 */
[[noreturn]] inline void failedOutputWrite(const std::string& path, int err) {
    std::stringstream msg;
    msg << "Cannot write to <" << path << ">";
    if (err != 0) {
        msg << ": " << std::strerror(err);
    }
    msg << ".";
    throw std::runtime_error(msg.str());
}

class WriteFileCSV : public WriteStreamCSV {
public:
    WriteFileCSV(const std::map<std::string, std::string>& rwOperation, const SymbolTable& symbolTable,
            const RecordTable& recordTable)
            : WriteStreamCSV(rwOperation, symbolTable, recordTable),
              path(getFileName(rwOperation)),
              file(path, std::ios::out | std::ios::binary) {
        if (getOr(rwOperation, "headers", "false") == "true") {
            file << rwOperation.at("attributeNames") << std::endl;
        }
        if (!file.is_open()) {
            std::stringstream errorMessage;
            errorMessage << "Cannot write to <" << getFileName(rwOperation) << ">.";
            throw std::invalid_argument(errorMessage.str());
        }
        file << std::setprecision(std::numeric_limits<RamFloat>::max_digits10);
    }

    ~WriteFileCSV() override {
        stopCacheDropper();
        if (cacheFd >= 0) {
            ::close(cacheFd);
        }
    }

protected:
    const std::string path;
    std::ofstream file;
    void writeNullary() override {
        file << "()\n";
    }

    /**
     * Streaming: keep the page cache of a file written during evaluation small, so that it does
     * not fill the memory evaluation needs. SOUFFLE_STREAM_CACHE selects how:
     * - lag (default): every 1 GiB, drop the pages more than 48 GiB behind the end. A background
     *   thread of this file does it, never the thread that writes: dropping dirty pages makes
     *   the caller write them to disk first, and a writer doing that fell behind evaluation (on a
     *   fast loop the end of the run then waited seconds for the file). Where the kernel can tell
     *   (cachestat, Linux 6.5+) the thread only drops ranges the kernel has already written back
     *   and looks again later otherwise, so it starts no disk writes of its own;
     * - sync: every 1 GiB, write the bytes older than 1 GiB to disk, wait, and drop them (on the
     *   writing thread);
     * - keep: leave the pages to the kernel.
     */
    void streamWritten(std::size_t bytes) override {
#ifdef __linux__
        enum Mode { Lag, Sync, Keep };
        static const Mode mode = []() {
            const char* v = std::getenv("SOUFFLE_STREAM_CACHE");
            const std::string m = v == nullptr ? "" : v;
            return m == "sync" ? Sync : m == "keep" ? Keep : Lag;
        }();
        constexpr std::size_t step = std::size_t(1) << 30;
        const std::size_t behind = mode == Sync ? step : 48 * step;
        if (mode == Keep || bytes < requestedUpTo + behind + step) {
            return;
        }
        // bytes below `end` were handed to write() long ago (the stream buffers less than a block)
        const std::size_t end = (bytes - behind) & ~std::size_t(4095);
        if (mode == Lag) {
            requestedUpTo = end;
            if (!dropper) {
                dropper = std::make_unique<CacheDropper>();
                dropper->thread = std::thread([this]() { cacheDropperLoop(); });
            }
            {
                std::lock_guard<std::mutex> lock(dropper->mutex);
                dropper->target = end;
            }
            dropper->changed.notify_all();
            return;
        }
        if (cacheFd < 0) {
            cacheFd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
            if (cacheFd < 0) {
                return;
            }
        }
        const auto from = static_cast<off_t>(droppedUpTo);
        const auto len = static_cast<off_t>(end - droppedUpTo);
        ::sync_file_range(cacheFd, from, len,
                SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER);
        ::posix_fadvise(cacheFd, from, len, POSIX_FADV_DONTNEED);
        droppedUpTo = end;
        requestedUpTo = end;
#else
        (void)bytes;
#endif
    }
    int cacheFd = -1;
    std::size_t droppedUpTo = 0;    // page cache dropped below this offset
    std::size_t requestedUpTo = 0;  // dropping asked for below this offset (writing thread)
#ifdef __linux__
    /** Background thread that drops the page cache of this file (SOUFFLE_STREAM_CACHE=lag). */
    struct CacheDropper {
        std::mutex mutex;
        std::condition_variable changed;
        std::size_t target = 0;  // drop below this offset
        bool stop = false;
        std::thread thread;
    };
    std::unique_ptr<CacheDropper> dropper;

    /**
     * True if [from, from+len) of the file still has dirty or writeback pages. False if it has
     * none, or if the kernel cannot tell (then the range is dropped anyway, which may write it).
     */
    bool rangeNotWritten(off_t from, off_t len) const {
#ifdef __NR_cachestat
        struct {
            std::uint64_t off, len;
        } range{static_cast<std::uint64_t>(from), static_cast<std::uint64_t>(len)};
        struct {
            std::uint64_t cache, dirty, writeback, evicted, recentlyEvicted;
        } stat{};
        if (::syscall(__NR_cachestat, cacheFd, &range, &stat, 0) == 0) {
            return stat.dirty + stat.writeback > 0;
        }
#else
        (void)from;
        (void)len;
#endif
        return false;
    }

    /** Body of the cache dropping thread: drops 1 GiB ranges in file order up to the target. */
    void cacheDropperLoop() {
        constexpr std::size_t step = std::size_t(1) << 30;
        CacheDropper& d = *dropper;
        bool notWritten = false;  // the next range is not written back yet: look again later
        std::unique_lock<std::mutex> lock(d.mutex);
        while (true) {
            if (notWritten) {
                d.changed.wait_for(lock, std::chrono::milliseconds(250), [&] { return d.stop; });
            } else {
                d.changed.wait(lock, [&] { return d.stop || d.target > droppedUpTo; });
            }
            if (d.stop) {
                break;
            }
            const std::size_t target = d.target;
            lock.unlock();
            if (cacheFd < 0) {
                cacheFd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
            }
            if (cacheFd < 0) {
                lock.lock();
                break;
            }
            notWritten = false;
            while (droppedUpTo < target) {
                const std::size_t len = std::min(step, target - droppedUpTo);
                const auto from = static_cast<off_t>(droppedUpTo);
                if (rangeNotWritten(from, static_cast<off_t>(len))) {
                    notWritten = true;
                    break;
                }
                ::posix_fadvise(cacheFd, from, static_cast<off_t>(len), POSIX_FADV_DONTNEED);
                droppedUpTo += len;
                std::lock_guard<std::mutex> check(d.mutex);
                if (d.stop) {
                    break;
                }
            }
            lock.lock();
        }
    }
#endif

    /** Stop the cache dropping thread (waits for at most one 1 GiB range). */
    void stopCacheDropper() {
#ifdef __linux__
        if (!dropper) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(dropper->mutex);
            dropper->stop = true;
        }
        dropper->changed.notify_all();
        if (dropper->thread.joinable()) {
            dropper->thread.join();
        }
        dropper.reset();
#endif
    }

    void writeNextTuple(const RamDomain* tuple) override {
        writeNextTupleCSV(file, tuple);
    }

    std::size_t blockRows() const override {
        return 65536;
    }
    void formatBlock(Block& block) const override {
        formatBlockCSV(block);
    }
    void writeBlock(Block& block) override {
        errno = 0;
        file.write(block.text.data(), static_cast<std::streamsize>(block.text.size()));
        std::string().swap(block.text);
        if (!file) {
            failedOutputWrite(path, errno);
        }
    }

    /** Close the file; any failed write or close is an error. */
    void finish() override {
        stopCacheDropper();
        if (!file.is_open()) {
            return;
        }
        errno = 0;
        file.close();
        if (!file) {
            failedOutputWrite(path, errno);
        }
    }

    /**
     * Return given filename or construct from relation name.
     * Default name is [configured path]/[relation name].csv
     *
     * @param rwOperation map of IO configuration options
     * @return input filename
     */
    static std::string getFileName(const std::map<std::string, std::string>& rwOperation) {
        auto name = getOr(rwOperation, "filename", rwOperation.at("name") + ".csv");
        if (name.front() != '/') {
            name = getOr(rwOperation, "output-dir", ".") + "/" + name;
        }
        return name;
    }
};

#ifdef USE_LIBZ
class WriteGZipFileCSV : public WriteStreamCSV {
public:
    WriteGZipFileCSV(const std::map<std::string, std::string>& rwOperation, const SymbolTable& symbolTable,
            const RecordTable& recordTable)
            : WriteStreamCSV(rwOperation, symbolTable, recordTable),
              path(getFileName(rwOperation)),
              file(path, std::ios::out | std::ios::binary) {
        if (!file.is_open()) {
            std::stringstream errorMessage;
            errorMessage << "Cannot write to <" << getFileName(rwOperation) << ">.";
            throw std::invalid_argument(errorMessage.str());
        }
        if (getOr(rwOperation, "headers", "false") == "true") {
            file << rwOperation.at("attributeNames") << std::endl;
        }
        file << std::setprecision(std::numeric_limits<RamFloat>::max_digits10);
    }

    ~WriteGZipFileCSV() override = default;

protected:
    void writeNullary() override {
        file << "()\n";
    }

    void writeNextTuple(const RamDomain* tuple) override {
        writeNextTupleCSV(file, tuple);
    }

    std::size_t blockRows() const override {
        return 65536;
    }
    void formatBlock(Block& block) const override {
        formatBlockCSV(block);
    }
    void writeBlock(Block& block) override {
        errno = 0;
        file.write(block.text.data(), static_cast<std::streamsize>(block.text.size()));
        std::string().swap(block.text);
        if (!file) {
            failedOutputWrite(path, errno);
        }
    }

    /** Close the file; any failed write or close is an error. */
    void finish() override {
        if (!file.is_open()) {
            return;
        }
        errno = 0;
        file.close();
        if (!file) {
            failedOutputWrite(path, errno);
        }
    }

    /**
     * Return given filename or construct from relation name.
     * Default name is [configured path]/[relation name].csv
     *
     * @param rwOperation map of IO configuration options
     * @return input filename
     */
    static std::string getFileName(const std::map<std::string, std::string>& rwOperation) {
        auto name = getOr(rwOperation, "filename", rwOperation.at("name") + ".csv.gz");
        if (name.front() != '/') {
            name = getOr(rwOperation, "output-dir", ".") + "/" + name;
        }
        return name;
    }

    const std::string path;
    gzfstream::ogzfstream file;
};
#endif

class WriteCoutCSV : public WriteStreamCSV {
public:
    WriteCoutCSV(const std::map<std::string, std::string>& rwOperation, const SymbolTable& symbolTable,
            const RecordTable& recordTable)
            : WriteStreamCSV(rwOperation, symbolTable, recordTable) {
        std::cout << "---------------\n" << rwOperation.at("name");
        if (getOr(rwOperation, "headers", "false") == "true") {
            std::cout << "\n" << rwOperation.at("attributeNames");
        }
        std::cout << "\n===============\n";
        std::cout << std::setprecision(std::numeric_limits<RamFloat>::max_digits10);
    }

    ~WriteCoutCSV() override {
        std::cout << "===============\n";
    }

protected:
    void writeNullary() override {
        std::cout << "()\n";
    }

    void writeNextTuple(const RamDomain* tuple) override {
        writeNextTupleCSV(std::cout, tuple);
    }
};

class WriteCoutPrintSize : public WriteStream {
public:
    WriteCoutPrintSize(const std::map<std::string, std::string>& rwOperation, const SymbolTable& symbolTable,
            const RecordTable& recordTable)
            : WriteStream(rwOperation, symbolTable, recordTable), lease(souffle::getOutputLock().acquire()) {
        std::cout << rwOperation.at("name") << "\t";
    }

    ~WriteCoutPrintSize() override = default;

protected:
    void writeNullary() override {
        fatal("attempting to iterate over a print size operation");
    }

    void writeNextTuple(const RamDomain* /* tuple */) override {
        fatal("attempting to iterate over a print size operation");
    }

    void writeSize(std::size_t size) override {
        std::cout << size << "\n";
    }

    Lock::Lease lease;
};

class WriteFileCSVFactory : public WriteStreamFactory {
public:
    Own<WriteStream> getWriter(const std::map<std::string, std::string>& rwOperation,
            const SymbolTable& symbolTable, const RecordTable& recordTable) override {
#ifdef USE_LIBZ
        if (contains(rwOperation, "compress")) {
            return mk<WriteGZipFileCSV>(rwOperation, symbolTable, recordTable);
        }
#endif
        return mk<WriteFileCSV>(rwOperation, symbolTable, recordTable);
    }
    const std::string& getName() const override {
        static const std::string name = "file";
        return name;
    }
    ~WriteFileCSVFactory() override = default;
};

class WriteCoutCSVFactory : public WriteStreamFactory {
public:
    Own<WriteStream> getWriter(const std::map<std::string, std::string>& rwOperation,
            const SymbolTable& symbolTable, const RecordTable& recordTable) override {
        return mk<WriteCoutCSV>(rwOperation, symbolTable, recordTable);
    }

    const std::string& getName() const override {
        static const std::string name = "stdout";
        return name;
    }
    ~WriteCoutCSVFactory() override = default;
};

class WriteCoutPrintSizeFactory : public WriteStreamFactory {
public:
    Own<WriteStream> getWriter(const std::map<std::string, std::string>& rwOperation,
            const SymbolTable& symbolTable, const RecordTable& recordTable) override {
        return mk<WriteCoutPrintSize>(rwOperation, symbolTable, recordTable);
    }
    const std::string& getName() const override {
        static const std::string name = "stdoutprintsize";
        return name;
    }
    ~WriteCoutPrintSizeFactory() override = default;
};

} /* namespace souffle */
