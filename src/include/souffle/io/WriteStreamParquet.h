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
#include "souffle/io/ParquetIO.h"
#include "souffle/io/ParquetStreamUtil.h"
#include "souffle/io/WriteStream.h"
#include "souffle/utility/ContainerUtil.h"
#include "souffle/utility/FileUtil.h"
#include "souffle/utility/MiscUtil.h"
#include <algorithm>
#include <climits>
#include <cstddef>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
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
        if (!recordCols.empty()) {
            std::vector<std::string> text;
            recordsToText(block.data.data(), block.rows, text);
            block.payload = writer->prepare(block.data.data(), block.rows, arity, textDecoder(text));
            std::vector<RamDomain>().swap(block.data);
            return;
        }
        block.payload = writer->prepare(block.data.data(), block.rows, arity, decoder);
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
        if (pending > 0 && !recordCols.empty()) {
            std::vector<std::string> text;
            recordsToText(buffer.data(), pending, text);
            writer->write(buffer.data(), pending, arity, textDecoder(text));
        } else if (pending > 0) {
            writer->write(buffer.data(), pending, arity, decoder);
        }
        buffer.clear();
        pending = 0;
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

    /**
     * Replace each record/ADT value in `rows` tuples by -(k+1), where text[k] is its CSV text form.
     * Symbol indices are never negative, so textDecoder() can tell the two apart.
     */
    void recordsToText(RamDomain* data, std::size_t rows, std::vector<std::string>& text) const {
        auto* self = const_cast<WriteStreamParquet*>(this);  // outputRecord/outputADT only read
        text.reserve(rows * recordCols.size());
        std::ostringstream os;
        for (std::size_t r = 0; r < rows; ++r) {
            for (std::size_t c : recordCols) {
                RamDomain& value = data[r * arity + c];
                const std::string& type = typeAttributes[c];
                os.str("");
                if (type[0] == 'r') {
                    self->outputRecord(os, value, type);
                } else {
                    self->outputADT(os, value, type);
                }
                text.push_back(os.str());
                value = -static_cast<RamDomain>(text.size());
            }
        }
    }

    std::function<const std::string&(RamDomain)> textDecoder(const std::vector<std::string>& text) const {
        return [this, &text](RamDomain index) -> const std::string& {
            return index < 0 ? text[static_cast<std::size_t>(-(index + 1))] : symbolTable.decode(index);
        };
    }

    std::vector<std::size_t> recordCols;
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
