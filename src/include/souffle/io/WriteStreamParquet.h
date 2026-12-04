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
        if (pending > 0) {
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
