/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file WriteStreamParquet.h
 *
 * Writes a relation to an Apache Parquet file (IO=parquet).
 *
 ***********************************************************************/

#pragma once

#include "souffle/RamTypes.h"
#include "souffle/RecordTable.h"
#include "souffle/SymbolTable.h"
#include "souffle/io/FastTextFormat.h"
#include "souffle/io/ParquetIO.h"
#include "souffle/io/ParquetStreamUtil.h"
#include "souffle/io/WriteStream.h"
#include "souffle/utility/ContainerUtil.h"
#include "souffle/utility/FileUtil.h"
#include "souffle/utility/MiscUtil.h"
#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <cstddef>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace souffle {

class WriteStreamParquet : public WriteStream {
public:
    WriteStreamParquet(const std::map<std::string, std::string>& rwOperation, const SymbolTable& symbolTable,
            const RecordTable& recordTable)
            : WriteStream(rwOperation, symbolTable, recordTable),
              decoder([this](RamDomain index) -> const std::string& {
                  return this->symbolTable.decode(index);
              }) {
        const auto columns = parquetio::relationColumns(rwOperation, typeAttributes, arity, params);
        recordCols = parquetio::recordColumns(typeAttributes, arity);
        for (std::size_t c : recordCols) {
            // -1 (ADTs, records with float fields): the iostream text of outputRecord()/outputADT()
            recordNodes.push_back(fastTextEnabled() ? recordText.addColumn(typeAttributes[c], types) : -1);
        }
        rowBytes.reset(new std::atomic<std::size_t>[recordCols.size()]());

        parquetio::WriterOptions options;
        options.compression = getOr(rwOperation, "compression", options.compression);
        if (rwOperation.count("compression_level") > 0) {
            options.hasCompressionLevel = true;
            options.compressionLevel = static_cast<int>(
                    parquetio::parseIntParameter(rwOperation, "compression_level", 0, INT_MIN));
        }
        options.rowGroupSize =
                parquetio::parseIntParameter(rwOperation, "row_group_size", options.rowGroupSize, 1);
        options.dictionary = parquetio::parseBoolParameter(rwOperation, "dictionary", options.dictionary);
        if (IOPool* pool = IOPool::current()) {
            // --io-jobs > 1: also encode the columns of each batch in parallel
            options.threads = static_cast<unsigned>(pool->size());
        }

        batchRows = static_cast<std::size_t>(std::min<std::int64_t>(options.rowGroupSize, 65536));
        buffer.reserve(batchRows * arity);
        writer = parquetio::openWriter(getFileName(rwOperation), columns, RAM_DOMAIN_SIZE, options);
    }

    ~WriteStreamParquet() override {
        // writeAll() finishes the file through finish(); this only runs if it was interrupted.
        // Errors are not reported here: if writeAll() was interrupted, its exception
        // is already being reported by the caller.
        if (writer) {
            try {
                finish();
            } catch (...) {
            }
        }
    }

protected:
    void writeNullary() override {
        ++pending;
    }

    void writeNextTuple(const RamDomain* tuple) override {
        buffer.insert(buffer.end(), tuple, tuple + arity);
        if (++pending == batchRows) {
            flush();
        }
    }

    std::size_t blockRows() const override {
        return batchRows;
    }
    void formatBlock(Block& block) const override {
        block.payload = prepareRows(block.data.data(), block.rows);
        std::vector<RamDomain>().swap(block.data);
    }
    void writeBlock(Block& block) override {
        writer->writePrepared(std::static_pointer_cast<parquetio::PreparedBatch>(block.payload));
        block.payload.reset();
    }

    void finish() override {
        if (!writer) {
            return;
        }
        flush();
        auto done = std::move(writer);
        done->close();
    }

    void flush() {
        if (pending > 0 && arity == 0) {
            writer->write(buffer.data(), pending, arity, decoder);
        } else if (pending > 0) {
            writer->writePrepared(prepareRows(buffer.data(), pending));
        }
        buffer.clear();
        pending = 0;
    }

    /**
     * Convert `rows` tuples into a batch (thread-safe). Record and ADT columns are given to
     * the writer as their CSV text form; symbols are resolved by the writer with `decoder`.
     */
    std::shared_ptr<parquetio::PreparedBatch> prepareRows(const RamDomain* data, std::size_t rows) const {
        if (recordCols.empty()) {
            return writer->prepare(data, rows, arity, decoder);
        }
        std::vector<parquetio::TextColumn> text(recordCols.size());
        std::ostringstream os;
        auto* self = const_cast<WriteStreamParquet*>(this);  // outputRecord/outputADT only read
        for (std::size_t k = 0; k < recordCols.size(); ++k) {
            const std::size_t c = recordCols[k];
            const int node = recordNodes[k];
            const std::string& type = typeAttributes[c];
            parquetio::TextColumn& t = text[k];
            t.column = c;
            t.offsets.resize(rows + 1);
            t.offsets[0] = 0;
            const std::size_t seen = rowBytes[k].load(std::memory_order_relaxed);
            t.chars.reserve(rows * (seen > 0 ? seen + seen / 16 + 1 : 16));
            for (std::size_t r = 0; r < rows; ++r) {
                const RamDomain value = data[r * arity + c];
                if (node >= 0) {
                    recordText.append(t.chars, node, value, symbolTable, recordTable);
                } else {
                    os.str("");
                    if (type[0] == 'r') {
                        self->outputRecord(os, value, type);
                    } else {
                        self->outputADT(os, value, type);
                    }
                    t.chars.append(os.str());
                }
                if (t.chars.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
                    throw std::runtime_error("Parquet file of relation " + statsName + ": the text of column " +
                                             std::to_string(c) + " in one batch exceeds 2 GiB\n");
                }
                t.offsets[r + 1] = static_cast<std::int32_t>(t.chars.size());
            }
            if (rows > 0) {
                const std::size_t perRow = (t.chars.size() + rows - 1) / rows;
                std::size_t cur = rowBytes[k].load(std::memory_order_relaxed);
                while (perRow > cur && !rowBytes[k].compare_exchange_weak(cur, perRow, std::memory_order_relaxed)) {
                }
            }
        }
        return writer->prepare(data, rows, arity, decoder, std::move(text));
    }

    /** SOUFFLE_IO_FAST_FORMAT=0: record text through iostreams (outputRecord()), as CSV does. */
    static bool fastTextEnabled() {
        static const bool enabled = []() {
            const char* v = std::getenv("SOUFFLE_IO_FAST_FORMAT");
            return v == nullptr || std::string(v) != "0";
        }();
        return enabled;
    }

    /**
     * Return given filename or construct from relation name.
     * Default name is [configured path]/[relation name].parquet
     */
    static std::string getFileName(const std::map<std::string, std::string>& rwOperation) {
        auto name = getOr(rwOperation, "filename", rwOperation.at("name") + ".parquet");
        if (!isAbsolute(name)) {
            name = getOr(rwOperation, "output-dir", ".") + pathSeparator + name;
        }
        return name;
    }

    std::vector<std::size_t> recordCols;
    FastTextFormat recordText;
    std::vector<int> recordNodes;  // node in recordText of each record column, -1: iostream text
    // per record column: largest average text bytes per row of a batch so far (0: none yet)
    mutable std::unique_ptr<std::atomic<std::size_t>[]> rowBytes;
    const std::function<const std::string&(RamDomain)> decoder;
    std::unique_ptr<parquetio::Writer> writer;
    std::vector<RamDomain> buffer;
    std::size_t batchRows = 65536;
    std::size_t pending = 0;
};

class WriteParquetFactory : public WriteStreamFactory {
public:
    Own<WriteStream> getWriter(const std::map<std::string, std::string>& rwOperation,
            const SymbolTable& symbolTable, const RecordTable& recordTable) override {
        return mk<WriteStreamParquet>(rwOperation, symbolTable, recordTable);
    }

    const std::string& getName() const override {
        static const std::string name = "parquet";
        return name;
    }

    ~WriteParquetFactory() override = default;
};

} /* namespace souffle */
