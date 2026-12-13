/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file ReadStreamParquet.h
 *
 * Reads a relation from an Apache Parquet file (IO=parquet).
 * Columns are matched to attributes by position; names and types are checked.
 *
 ***********************************************************************/

#pragma once

#include "souffle/RamTypes.h"
#include "souffle/RecordTable.h"
#include "souffle/SymbolTable.h"
#include "souffle/io/ParquetIO.h"
#include "souffle/io/ParquetStreamUtil.h"
#include "souffle/io/ReadStream.h"
#include "souffle/utility/ContainerUtil.h"
#include "souffle/utility/FileUtil.h"
#include "souffle/utility/MiscUtil.h"
#include <algorithm>
#include <cstddef>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace souffle {

class ReadStreamParquet : public ReadStream {
public:
    ReadStreamParquet(const std::map<std::string, std::string>& rwOperation, SymbolTable& symbolTable,
            RecordTable& recordTable)
            : ReadStream(rwOperation, symbolTable, recordTable), fileName(getFileName(rwOperation)),
              width(typeAttributes.size()),
              encoder([this](const std::string& symbol) { return this->symbolTable.encode(symbol); }) {
        const auto columns = parquetio::relationColumns(rwOperation, typeAttributes, arity, params);
        recordCols = parquetio::recordColumns(typeAttributes, arity);

        if (!std::ifstream(fileName).good()) {
            // Like CSV input: a missing file is an error unless warnings are disabled (-w).
            if (getOr(rwOperation, "no-warn", "false") == "true") {
                return;
            }
            throw std::invalid_argument("Cannot open fact file " + fileName + "\n");
        }

        parquetio::ReaderOptions options;
        options.batchSize = parquetio::parseIntParameter(rwOperation, "batch_size", options.batchSize, 1);
        options.useThreads = parquetio::parseBoolParameter(rwOperation, "threads", options.useThreads);
        options.checkNames = parquetio::parseBoolParameter(rwOperation, "check_names", options.checkNames);
        options.preBuffer = parquetio::parseBoolParameter(rwOperation, "prebuffer", options.preBuffer);
        reader = parquetio::openReader(fileName, columns, RAM_DOMAIN_SIZE, options);
    }

    ~ReadStreamParquet() override = default;

protected:
    bool supportsBlocks() const override {
        return reader != nullptr && reader->supportsRaw();
    }

    bool nextBlock(Block& block) override {
        // the reader is kept until the stream is destroyed: blocks may still be converting
        auto raw = reader->nextRaw();
        if (!raw) {
            return false;
        }
        block.payload = std::move(raw);
        return true;
    }

    void parseBlock(Block& block) const override {
        const auto raw = std::static_pointer_cast<parquetio::RawBatch>(block.payload);
        block.rows = reader->convert(*raw, block.data, width, encoder);
        textToRecords(block.data.data(), block.rows);
        block.payload.reset();
    }

    Own<RamDomain[]> readNextTuple() override {
        while (position >= rows) {
            if (!reader) {
                return nullptr;
            }
            rows = reader->next(buffer, width, encoder);
            textToRecords(buffer.data(), rows);
            position = 0;
            if (rows == 0) {
                reader.reset();
                return nullptr;
            }
        }
        Own<RamDomain[]> tuple = mk<RamDomain[]>(width);
        std::copy_n(buffer.data() + position * width, width, tuple.get());
        ++position;
        return tuple;
    }

    /**
     * Return given filename or construct from relation name.
     * Default name is [configured path]/[relation name].parquet
     */
    static std::string getFileName(const std::map<std::string, std::string>& rwOperation) {
        auto name = getOr(rwOperation, "filename", rwOperation.at("name") + ".parquet");
        if (!isAbsolute(name)) {
            name = getOr(rwOperation, "fact-dir", ".") + pathSeparator + name;
        }
        return name;
    }

    /** Record/ADT columns were read as symbols: parse their text into records. */
    void textToRecords(RamDomain* data, std::size_t rows) const {
        if (recordCols.empty()) {
            return;
        }
        auto* self = const_cast<ReadStreamParquet*>(this);  // readRecord/readADT only pack records
        for (std::size_t r = 0; r < rows; ++r) {
            for (std::size_t c : recordCols) {
                RamDomain& value = data[r * width + c];
                const std::string text = symbolTable.decode(value);
                const std::string& type = typeAttributes[c];
                std::size_t consumed = 0;
                value = type[0] == 'r' ? self->readRecord(text, type, 0, &consumed)
                                       : self->readADT(text, type, 0, &consumed);
                if (text.find_first_not_of(' ', consumed) != std::string::npos) {
                    throw std::invalid_argument("Parquet file " + fileName + ": cannot parse '" + text +
                                                "' as " + type + "\n");
                }
            }
        }
    }

    std::vector<std::size_t> recordCols;
    const std::string fileName;
    const std::size_t width;
    const std::function<RamDomain(const std::string&)> encoder;
    std::unique_ptr<parquetio::Reader> reader;
    std::vector<RamDomain> buffer;
    std::size_t rows = 0;
    std::size_t position = 0;
};

class ReadParquetFactory : public ReadStreamFactory {
public:
    Own<ReadStream> getReader(const std::map<std::string, std::string>& rwOperation, SymbolTable& symbolTable,
            RecordTable& recordTable) override {
        return mk<ReadStreamParquet>(rwOperation, symbolTable, recordTable);
    }

    const std::string& getName() const override {
        static const std::string name = "parquet";
        return name;
    }

    ~ReadParquetFactory() override = default;
};

} /* namespace souffle */
