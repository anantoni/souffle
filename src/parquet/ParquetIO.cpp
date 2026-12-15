/*
 * Souffle - A Datalog Compiler
 * Copyright (c) 2026, The Souffle Developers. All rights reserved
 * Licensed under the Universal Permissive License v 1.0 as shown at:
 * - https://opensource.org/licenses/UPL
 * - <souffle root>/licenses/SOUFFLE-UPL.txt
 */

/************************************************************************
 *
 * @file ParquetIO.cpp
 *
 * Apache Parquet reader/writer behind souffle/io/ParquetIO.h.
 * This is the only translation unit that includes Arrow headers
 * (Arrow needs C++20; the rest of Soufflé stays C++17).
 *
 ***********************************************************************/

#include "souffle/io/ParquetIO.h"

#include <arrow/api.h>
#include <arrow/io/file.h>
#include <arrow/util/compression.h>
#include <arrow/util/thread_pool.h>
#include <parquet/arrow/reader.h>
#include <parquet/arrow/writer.h>
#include <parquet/file_reader.h>
#include <parquet/metadata.h>
#include <parquet/properties.h>

#include <algorithm>
#include <bit>
#include <cctype>
#include <limits>
#include <atomic>
#include <map>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

namespace souffle {
namespace parquetio {

namespace {

/** Name of the placeholder column used to store nullary relations. */
constexpr const char* NULLARY_COLUMN = "__souffle_nullary";

[[noreturn]] void fail(const std::string& path, const std::string& message) {
    throw std::runtime_error("Parquet file " + path + ": " + message + "\n");
}

void check(const arrow::Status& status, const std::string& path, const std::string& what) {
    if (!status.ok()) {
        fail(path, what + ": " + status.ToString());
    }
}

template <typename T>
T unwrap(arrow::Result<T>&& result, const std::string& path, const std::string& what) {
    if (!result.ok()) {
        fail(path, what + ": " + result.status().ToString());
    }
    return std::move(result).ValueUnsafe();
}

const char* kindName(ColumnKind kind) {
    switch (kind) {
        case ColumnKind::Signed: return "number (signed integer)";
        case ColumnKind::Unsigned: return "unsigned (unsigned integer)";
        case ColumnKind::Float: return "float (floating point)";
        case ColumnKind::Symbol: return "symbol (UTF-8 string)";
    }
    return "?";
}

bool isIntegerType(arrow::Type::type id) {
    switch (id) {
        case arrow::Type::INT8:
        case arrow::Type::INT16:
        case arrow::Type::INT32:
        case arrow::Type::INT64:
        case arrow::Type::UINT8:
        case arrow::Type::UINT16:
        case arrow::Type::UINT32:
        case arrow::Type::UINT64: return true;
        default: return false;
    }
}

bool isStringType(arrow::Type::type id) {
    switch (id) {
        case arrow::Type::STRING:
        case arrow::Type::LARGE_STRING:
        case arrow::Type::BINARY:
        case arrow::Type::LARGE_BINARY: return true;
        default: return false;
    }
}

bool compatible(ColumnKind kind, const arrow::DataType& type) {
    switch (kind) {
        case ColumnKind::Signed:
        case ColumnKind::Unsigned: return isIntegerType(type.id());
        case ColumnKind::Float: return type.id() == arrow::Type::FLOAT || type.id() == arrow::Type::DOUBLE;
        case ColumnKind::Symbol:
            if (type.id() == arrow::Type::DICTIONARY) {
                const auto& dict = static_cast<const arrow::DictionaryType&>(type);
                return isStringType(dict.value_type()->id());
            }
            return isStringType(type.id());
    }
    return false;
}

/** Type name for messages; dictionary-encoded strings are shown as their value type. */
std::string typeName(const arrow::DataType& type) {
    if (type.id() == arrow::Type::DICTIONARY) {
        return static_cast<const arrow::DictionaryType&>(type).value_type()->ToString();
    }
    return type.ToString();
}

std::string columnLabel(std::size_t index, const std::string& name) {
    std::stringstream ss;
    ss << "column " << (index + 1) << " '" << name << "'";
    return ss.str();
}

// ---------------------------------------------------------------------
// Reader
// ---------------------------------------------------------------------

/** Per-column cache from dictionary index to interned symbol. */
template <typename Dom>
struct DictionaryCache {
    std::shared_ptr<arrow::Array> dictionary;
    std::vector<Dom> codes;
    std::vector<std::uint8_t> known;

    void reset(const std::shared_ptr<arrow::Array>& dict) {
        dictionary = dict;
        codes.assign(dict->length(), 0);
        known.assign(dict->length(), 0);
    }
};

/**
 * Dictionary-index to symbol cache shared by threads converting batches of one file:
 * a value is interned by the first thread that needs it (two threads may both intern
 * it; the symbol table returns the same code to both).
 */
template <typename Dom>
class SharedDictionaryCache {
public:
    struct Entry {
        std::shared_ptr<arrow::Array> dictionary;
        std::unique_ptr<std::atomic<Dom>[]> codes;
        std::unique_ptr<std::atomic<std::uint8_t>[]> known;
        // cooperative interning of the whole dictionary (see internAll())
        std::size_t chunks = 0;
        std::atomic<std::size_t> nextChunk{0};
        std::atomic<std::size_t> doneChunks{0};
        std::mutex mutex;
        std::condition_variable done;
    };

    /** Dictionary values interned per chunk by internAll(). */
    static constexpr std::size_t CHUNK = 2048;

    std::shared_ptr<Entry> get(const std::shared_ptr<arrow::Array>& dictionary) {
        std::lock_guard<std::mutex> lock(mutex);
        auto& entry = entries[dictionary.get()];
        if (!entry) {
            entry = std::make_shared<Entry>();
            entry->dictionary = dictionary;
            const auto n = static_cast<std::size_t>(dictionary->length());
            entry->codes = std::make_unique<std::atomic<Dom>[]>(n);
            entry->known = std::make_unique<std::atomic<std::uint8_t>[]>(n);
            for (std::size_t i = 0; i < n; ++i) {
                entry->known[i].store(0, std::memory_order_relaxed);
            }
            entry->chunks = (n + CHUNK - 1) / CHUNK;
        }
        return entry;
    }

private:
    std::mutex mutex;
    std::map<const arrow::Array*, std::shared_ptr<Entry>> entries;
};

struct RawBatchImpl final : public RawBatch {
    std::shared_ptr<arrow::RecordBatch> batch;
    std::int64_t firstRow = 0;  // rows read before this batch (for messages)
};

class ReaderImpl final : public Reader {
public:
    ReaderImpl(const std::string& path, const std::vector<ColumnSpec>& columns, unsigned domainBits,
            const ReaderOptions& options)
            : path(path), columns(columns), domainBits(domainBits) {
        if (domainBits != 32 && domainBits != 64) {
            fail(path, "unsupported RAM domain size " + std::to_string(domainBits));
        }
        if (options.batchSize <= 0) {
            fail(path, "batch size must be positive");
        }

        parquet::arrow::FileReaderBuilder builder;
        check(builder.OpenFile(path, /* memory_map */ false), path, "cannot open for reading");

        const auto metadata = builder.raw_reader()->metadata();
        totalRows = metadata->num_rows();

        parquet::ArrowReaderProperties properties;
        properties.set_batch_size(options.batchSize);
        properties.set_use_threads(options.useThreads);
        properties.set_pre_buffer(options.preBuffer);
        // Symbol columns that are dictionary-encoded in every row group are read as
        // dictionary arrays, so each distinct string is interned into the symbol table
        // once per dictionary. Plain-encoded columns are read as plain strings: turning
        // them into dictionaries would hash every value a second time.
        const int leafColumns = metadata->schema()->num_columns();
        for (std::size_t i = 0; i < columns.size() && static_cast<int>(i) < leafColumns; ++i) {
            if (columns[i].kind == ColumnKind::Symbol &&
                    fullyDictionaryEncoded(*metadata, static_cast<int>(i))) {
                properties.set_read_dictionary(static_cast<int>(i), true);
            }
        }
        builder.properties(properties);
        fileReader = unwrap(builder.Build(), path, "cannot open for reading");

        std::shared_ptr<arrow::Schema> schema;
        check(fileReader->GetSchema(&schema), path, "cannot read schema");
        checkSchema(*schema, options.checkNames);

        if (!columns.empty()) {
            batchReader = unwrap(fileReader->GetRecordBatchReader(), path, "cannot read");
        }
    }

    std::size_t next(std::vector<std::int32_t>& out, std::size_t stride,
            const std::function<std::int32_t(const std::string&)>& encode) override {
        if (domainBits != 32) {
            fail(path, "reader opened for 64-bit domain but called with 32-bit tuples");
        }
        return nextImpl(out, stride, encode, dictCache32);
    }

    std::size_t next(std::vector<std::int64_t>& out, std::size_t stride,
            const std::function<std::int64_t(const std::string&)>& encode) override {
        if (domainBits != 64) {
            fail(path, "reader opened for 32-bit domain but called with 64-bit tuples");
        }
        return nextImpl(out, stride, encode, dictCache64);
    }

    bool supportsRaw() const override {
        return !columns.empty();
    }

    std::shared_ptr<RawBatch> nextRaw() override {
        if (columns.empty()) {
            fail(path, "internal error: raw batches of a nullary relation");
        }
        std::shared_ptr<arrow::RecordBatch> batch;
        while (true) {
            check(batchReader->ReadNext(&batch), path, "read error");
            if (batch == nullptr) {
                return nullptr;
            }
            if (batch->num_rows() > 0) {
                break;
            }
        }
        auto raw = std::make_shared<RawBatchImpl>();
        raw->batch = batch;
        raw->firstRow = rowsRead;
        rowsRead += batch->num_rows();
        return raw;
    }

    std::size_t convert(const RawBatch& batch, std::vector<std::int32_t>& out, std::size_t stride,
            const std::function<std::int32_t(const std::string&)>& encode) const override {
        if (domainBits != 32) {
            fail(path, "reader opened for 64-bit domain but called with 32-bit tuples");
        }
        return convertRaw(batch, out, stride, encode, sharedCache32);
    }

    std::size_t convert(const RawBatch& batch, std::vector<std::int64_t>& out, std::size_t stride,
            const std::function<std::int64_t(const std::string&)>& encode) const override {
        if (domainBits != 64) {
            fail(path, "reader opened for 32-bit domain but called with 64-bit tuples");
        }
        return convertRaw(batch, out, stride, encode, sharedCache64);
    }

private:
    template <typename Dom>
    std::size_t convertRaw(const RawBatch& raw, std::vector<Dom>& out, std::size_t stride,
            const std::function<Dom(const std::string&)>& encode,
            std::vector<SharedDictionaryCache<Dom>>& caches) const {
        if (stride < columns.size()) {
            fail(path, "internal error: tuple stride smaller than the number of columns");
        }
        const auto& impl = static_cast<const RawBatchImpl&>(raw);
        const auto& batch = *impl.batch;
        const auto rows = static_cast<std::size_t>(batch.num_rows());
        out.assign(rows * stride, 0);
        for (std::size_t c = 0; c < columns.size(); ++c) {
            const arrow::Array& array = *batch.column(static_cast<int>(c));
            if (columns[c].kind == ColumnKind::Symbol && array.type_id() == arrow::Type::DICTIONARY) {
                if (array.null_count() > 0) {
                    fail(path, columnLabel(c, columns[c].name) +
                                       " contains null values; Soufflé relations cannot hold nulls");
                }
                sharedDictionarySymbols<Dom>(static_cast<const arrow::DictionaryArray&>(array), c,
                        out.data() + c, stride, encode, caches[c]);
            } else {
                DictionaryCache<Dom> unused;
                convertColumn<Dom>(array, c, out.data() + c, stride, encode, unused, impl.firstRow);
            }
        }
        return rows;
    }

    template <typename Dom>
    void sharedDictionarySymbols(const arrow::DictionaryArray& array, std::size_t c, Dom* out,
            std::size_t stride, const std::function<Dom(const std::string&)>& encode,
            SharedDictionaryCache<Dom>& cache) const {
        const auto& dictionary = array.dictionary();
        const auto type = dictionary->type_id();
        if (type != arrow::Type::STRING && type != arrow::Type::BINARY &&
                type != arrow::Type::LARGE_STRING && type != arrow::Type::LARGE_BINARY) {
            fail(path, columnLabel(c, columns[c].name) + ": unexpected dictionary value type " +
                               dictionary->type()->ToString());
        }
        const bool large = (type == arrow::Type::LARGE_STRING || type == arrow::Type::LARGE_BINARY);
        auto entry = cache.get(dictionary);
        std::string scratch;
        const auto n = array.length();
        if (!lazyDictionaries()) {
            // Every thread that meets this dictionary helps to intern all of its values,
            // chunk by chunk, so each string is interned exactly once and no two threads
            // intern the same strings; then the codes are only looked up.
            using Cache = SharedDictionaryCache<Dom>;
            while (true) {
                const std::size_t chunk = entry->nextChunk.fetch_add(1);
                if (chunk >= entry->chunks) {
                    break;
                }
                const auto end = std::min<std::int64_t>(
                        dictionary->length(), static_cast<std::int64_t>((chunk + 1) * Cache::CHUNK));
                for (auto k = static_cast<std::int64_t>(chunk * Cache::CHUNK); k < end; ++k) {
                    const auto view = large ? static_cast<const arrow::LargeBinaryArray&>(*dictionary).GetView(k)
                                            : static_cast<const arrow::BinaryArray&>(*dictionary).GetView(k);
                    scratch.assign(view.data(), view.size());
                    entry->codes[static_cast<std::size_t>(k)].store(encode(scratch), std::memory_order_relaxed);
                }
                if (entry->doneChunks.fetch_add(1, std::memory_order_acq_rel) + 1 == entry->chunks) {
                    std::lock_guard<std::mutex> lock(entry->mutex);
                    entry->done.notify_all();
                }
            }
            if (entry->doneChunks.load(std::memory_order_acquire) < entry->chunks) {
                std::unique_lock<std::mutex> lock(entry->mutex);
                entry->done.wait(lock, [&]() {
                    return entry->doneChunks.load(std::memory_order_acquire) == entry->chunks;
                });
            }
            for (std::int64_t i = 0; i < n; ++i) {
                const auto index = static_cast<std::size_t>(array.GetValueIndex(i));
                out[static_cast<std::size_t>(i) * stride] = entry->codes[index].load(std::memory_order_relaxed);
            }
            return;
        }
        for (std::int64_t i = 0; i < n; ++i) {
            const auto index = static_cast<std::size_t>(array.GetValueIndex(i));
            Dom code;
            if (entry->known[index].load(std::memory_order_acquire) != 0) {
                code = entry->codes[index].load(std::memory_order_relaxed);
            } else {
                const auto view =
                        large ? static_cast<const arrow::LargeBinaryArray&>(*dictionary)
                                        .GetView(static_cast<std::int64_t>(index))
                              : static_cast<const arrow::BinaryArray&>(*dictionary)
                                        .GetView(static_cast<std::int64_t>(index));
                scratch.assign(view.data(), view.size());
                code = encode(scratch);
                entry->codes[index].store(code, std::memory_order_relaxed);
                entry->known[index].store(1, std::memory_order_release);
            }
            out[static_cast<std::size_t>(i) * stride] = code;
        }
    }

    /** SOUFFLE_PARQUET_DICT=lazy: intern dictionary values on first use (for measurements). */
    static bool lazyDictionaries() {
        static const bool lazy = []() {
            const char* v = std::getenv("SOUFFLE_PARQUET_DICT");
            return v != nullptr && std::string(v) == "lazy";
        }();
        return lazy;
    }

    static bool fullyDictionaryEncoded(const parquet::FileMetaData& metadata, int column) {
        for (int rg = 0; rg < metadata.num_row_groups(); ++rg) {
            const auto chunk = metadata.RowGroup(rg)->ColumnChunk(column);
            if (!chunk->has_dictionary_page()) {
                return false;
            }
            for (const auto& stats : chunk->encoding_stats()) {
                const bool dataPage = stats.page_type == parquet::PageType::DATA_PAGE ||
                                      stats.page_type == parquet::PageType::DATA_PAGE_V2;
                if (dataPage && stats.count > 0 && stats.encoding != parquet::Encoding::RLE_DICTIONARY &&
                        stats.encoding != parquet::Encoding::PLAIN_DICTIONARY) {
                    return false;
                }
            }
        }
        return true;
    }

    void checkSchema(const arrow::Schema& schema, bool checkNames) {
        const auto fields = schema.fields();

        if (columns.empty()) {
            // Nullary relation: written by Soufflé as one boolean placeholder column;
            // any file with zero columns is accepted as well.
            if (fields.empty() || (fields.size() == 1 && fields[0]->name() == NULLARY_COLUMN)) {
                return;
            }
            fail(path, "relation is nullary but the file has " + std::to_string(fields.size()) + " columns");
        }

        if (fields.size() != columns.size()) {
            std::stringstream ss;
            ss << "file has " << fields.size() << " columns (";
            for (std::size_t i = 0; i < fields.size(); ++i) {
                ss << (i > 0 ? ", " : "") << fields[i]->name() << ": " << typeName(*fields[i]->type());
            }
            ss << ") but the relation has " << columns.size() << " attributes";
            fail(path, ss.str());
        }

        for (std::size_t i = 0; i < columns.size(); ++i) {
            const auto& field = *fields[i];
            if (checkNames && field.name() != columns[i].name) {
                fail(path, columnLabel(i, field.name()) + " does not match attribute '" + columns[i].name +
                                   "' (columns are matched by position; set check_names=false "
                                   "to ignore names)");
            }
            if (!compatible(columns[i].kind, *field.type())) {
                fail(path, columnLabel(i, field.name()) + " has type " + typeName(*field.type()) +
                                   " but attribute '" + columns[i].name + "' has Soufflé type " +
                                   kindName(columns[i].kind));
            }
        }
    }

    template <typename Dom, typename Cache>
    std::size_t nextImpl(std::vector<Dom>& out, std::size_t stride,
            const std::function<Dom(const std::string&)>& encode, Cache& caches) {
        if (columns.empty()) {
            // Nullary relation: a single empty tuple if the file has any row.
            if (nullaryDone) {
                return 0;
            }
            nullaryDone = true;
            if (totalRows == 0) {
                return 0;
            }
            out.assign(stride, 0);
            return 1;
        }
        if (stride < columns.size()) {
            fail(path, "internal error: tuple stride smaller than the number of columns");
        }
        if (caches.size() != columns.size()) {
            caches.resize(columns.size());
        }

        std::shared_ptr<arrow::RecordBatch> batch;
        while (true) {
            check(batchReader->ReadNext(&batch), path, "read error");
            if (batch == nullptr) {
                return 0;
            }
            if (batch->num_rows() > 0) {
                break;
            }
        }

        const auto rows = static_cast<std::size_t>(batch->num_rows());
        out.assign(rows * stride, 0);
        for (std::size_t c = 0; c < columns.size(); ++c) {
            convertColumn<Dom>(*batch->column(static_cast<int>(c)), c, out.data() + c, stride, encode,
                    caches[c], rowsRead);
        }
        rowsRead += static_cast<std::int64_t>(rows);
        return rows;
    }

    template <typename Dom>
    void convertColumn(const arrow::Array& array, std::size_t c, Dom* out, std::size_t stride,
            const std::function<Dom(const std::string&)>& encode, DictionaryCache<Dom>& cache,
            std::int64_t baseRow) const {
        if (array.null_count() > 0) {
            fail(path, columnLabel(c, columns[c].name) +
                               " contains null values; Soufflé relations cannot hold nulls");
        }
        switch (columns[c].kind) {
            case ColumnKind::Signed: convertIntegers<Dom, Dom>(array, c, out, stride, baseRow); break;
            case ColumnKind::Unsigned:
                convertIntegers<Dom, std::make_unsigned_t<Dom>>(array, c, out, stride, baseRow);
                break;
            case ColumnKind::Float: convertFloats<Dom>(array, out, stride); break;
            case ColumnKind::Symbol: convertSymbols<Dom>(array, c, out, stride, encode, cache); break;
        }
    }

    template <typename Dom, typename Target, typename ArrowType>
    void integerLoop(const arrow::Array& array, std::size_t c, Dom* out, std::size_t stride,
            std::int64_t baseRow) const {
        using Source = typename ArrowType::c_type;
        constexpr bool alwaysFits =
                std::cmp_greater_equal(
                        std::numeric_limits<Source>::min(), std::numeric_limits<Target>::min()) &&
                std::cmp_less_equal(std::numeric_limits<Source>::max(), std::numeric_limits<Target>::max());
        const auto& typed = static_cast<const arrow::NumericArray<ArrowType>&>(array);
        const Source* values = typed.raw_values();
        const auto n = typed.length();
        for (std::int64_t i = 0; i < n; ++i) {
            const Source v = values[i];
            if constexpr (!alwaysFits) {
                if (!std::in_range<Target>(v)) {
                    std::stringstream ss;
                    ss << columnLabel(c, columns[c].name) << ", row " << (baseRow + i + 1) << ": value "
                       << +v << " does not fit the " << domainBits << "-bit Soufflé type "
                       << kindName(columns[c].kind);
                    fail(path, ss.str());
                }
            }
            out[static_cast<std::size_t>(i) * stride] = std::bit_cast<Dom>(static_cast<Target>(v));
        }
    }

    template <typename Dom, typename Target>
    void convertIntegers(const arrow::Array& array, std::size_t c, Dom* out, std::size_t stride,
            std::int64_t baseRow) const {
        switch (array.type_id()) {
            case arrow::Type::INT8: integerLoop<Dom, Target, arrow::Int8Type>(array, c, out, stride, baseRow); break;
            case arrow::Type::INT16: integerLoop<Dom, Target, arrow::Int16Type>(array, c, out, stride, baseRow); break;
            case arrow::Type::INT32: integerLoop<Dom, Target, arrow::Int32Type>(array, c, out, stride, baseRow); break;
            case arrow::Type::INT64: integerLoop<Dom, Target, arrow::Int64Type>(array, c, out, stride, baseRow); break;
            case arrow::Type::UINT8: integerLoop<Dom, Target, arrow::UInt8Type>(array, c, out, stride, baseRow); break;
            case arrow::Type::UINT16:
                integerLoop<Dom, Target, arrow::UInt16Type>(array, c, out, stride, baseRow);
                break;
            case arrow::Type::UINT32:
                integerLoop<Dom, Target, arrow::UInt32Type>(array, c, out, stride, baseRow);
                break;
            case arrow::Type::UINT64:
                integerLoop<Dom, Target, arrow::UInt64Type>(array, c, out, stride, baseRow);
                break;
            default:
                fail(path, columnLabel(c, columns[c].name) + ": unexpected type " + array.type()->ToString());
        }
    }

    template <typename Dom>
    void convertFloats(const arrow::Array& array, Dom* out, std::size_t stride) const {
        using RamFloatT = std::conditional_t<sizeof(Dom) == 8, double, float>;
        const auto n = array.length();
        if (array.type_id() == arrow::Type::FLOAT) {
            const float* values = static_cast<const arrow::FloatArray&>(array).raw_values();
            for (std::int64_t i = 0; i < n; ++i) {
                out[static_cast<std::size_t>(i) * stride] =
                        std::bit_cast<Dom>(static_cast<RamFloatT>(values[i]));
            }
        } else {
            const double* values = static_cast<const arrow::DoubleArray&>(array).raw_values();
            for (std::int64_t i = 0; i < n; ++i) {
                out[static_cast<std::size_t>(i) * stride] =
                        std::bit_cast<Dom>(static_cast<RamFloatT>(values[i]));
            }
        }
    }

    template <typename Dom, typename StringArrayT>
    void plainStrings(const arrow::Array& array, Dom* out, std::size_t stride,
            const std::function<Dom(const std::string&)>& encode) const {
        std::string scratch;
        const auto& typed = static_cast<const StringArrayT&>(array);
        const auto n = typed.length();
        for (std::int64_t i = 0; i < n; ++i) {
            const auto view = typed.GetView(i);
            scratch.assign(view.data(), view.size());
            out[static_cast<std::size_t>(i) * stride] = encode(scratch);
        }
    }

    template <typename Dom, typename StringArrayT>
    void dictionaryStrings(const arrow::DictionaryArray& array, Dom* out, std::size_t stride,
            const std::function<Dom(const std::string&)>& encode, DictionaryCache<Dom>& cache) const {
        std::string scratch;
        const auto& dictionary = array.dictionary();
        if (cache.dictionary != dictionary) {
            cache.reset(dictionary);
        }
        const auto& values = static_cast<const StringArrayT&>(*dictionary);
        const auto n = array.length();
        for (std::int64_t i = 0; i < n; ++i) {
            const auto index = static_cast<std::size_t>(array.GetValueIndex(i));
            if (!cache.known[index]) {
                const auto view = values.GetView(static_cast<std::int64_t>(index));
                scratch.assign(view.data(), view.size());
                cache.codes[index] = encode(scratch);
                cache.known[index] = 1;
            }
            out[static_cast<std::size_t>(i) * stride] = cache.codes[index];
        }
    }

    template <typename Dom>
    void convertSymbols(const arrow::Array& array, std::size_t c, Dom* out, std::size_t stride,
            const std::function<Dom(const std::string&)>& encode, DictionaryCache<Dom>& cache) const {
        switch (array.type_id()) {
            case arrow::Type::STRING:
            case arrow::Type::BINARY:
                plainStrings<Dom, arrow::BinaryArray>(array, out, stride, encode);
                break;
            case arrow::Type::LARGE_STRING:
            case arrow::Type::LARGE_BINARY:
                plainStrings<Dom, arrow::LargeBinaryArray>(array, out, stride, encode);
                break;
            case arrow::Type::DICTIONARY: {
                const auto& dict = static_cast<const arrow::DictionaryArray&>(array);
                switch (dict.dictionary()->type_id()) {
                    case arrow::Type::STRING:
                    case arrow::Type::BINARY:
                        dictionaryStrings<Dom, arrow::BinaryArray>(dict, out, stride, encode, cache);
                        break;
                    case arrow::Type::LARGE_STRING:
                    case arrow::Type::LARGE_BINARY:
                        dictionaryStrings<Dom, arrow::LargeBinaryArray>(dict, out, stride, encode, cache);
                        break;
                    default:
                        fail(path, columnLabel(c, columns[c].name) + ": unexpected dictionary value type " +
                                           dict.dictionary()->type()->ToString());
                }
                break;
            }
            default:
                fail(path, columnLabel(c, columns[c].name) + ": unexpected type " + array.type()->ToString());
        }
    }

    const std::string path;
    const std::vector<ColumnSpec> columns;
    const unsigned domainBits;
    std::unique_ptr<parquet::arrow::FileReader> fileReader;
    std::unique_ptr<arrow::RecordBatchReader> batchReader;
    std::int64_t totalRows = 0;
    std::int64_t rowsRead = 0;
    bool nullaryDone = false;
    std::vector<DictionaryCache<std::int32_t>> dictCache32;
    std::vector<DictionaryCache<std::int64_t>> dictCache64;
    // used by convert(), which is const and may run on several threads
    mutable std::vector<SharedDictionaryCache<std::int32_t>> sharedCache32{columns.size()};
    mutable std::vector<SharedDictionaryCache<std::int64_t>> sharedCache64{columns.size()};
};

// ---------------------------------------------------------------------
// Writer
// ---------------------------------------------------------------------

arrow::Compression::type parseCompression(const std::string& path, const std::string& name) {
    std::string lower;
    for (char ch : name) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    arrow::Compression::type codec;
    if (lower == "none" || lower == "uncompressed") {
        codec = arrow::Compression::UNCOMPRESSED;
    } else if (lower == "snappy") {
        codec = arrow::Compression::SNAPPY;
    } else if (lower == "zstd") {
        codec = arrow::Compression::ZSTD;
    } else if (lower == "gzip") {
        codec = arrow::Compression::GZIP;
    } else if (lower == "lz4") {
        codec = arrow::Compression::LZ4;
    } else if (lower == "brotli") {
        codec = arrow::Compression::BROTLI;
    } else {
        fail(path, "unknown compression '" + name + "' (expected none, snappy, zstd, gzip, lz4 or brotli)");
    }
    if (!arrow::util::Codec::IsAvailable(codec)) {
        fail(path, "compression '" + name + "' is not available in this Arrow build");
    }
    return codec;
}

/** Arrow thread pool used to encode columns in parallel (WriterOptions::threads). */
::arrow::internal::Executor* writerExecutor(const std::string& path, unsigned threads) {
    static std::mutex mutex;
    static std::shared_ptr<::arrow::internal::ThreadPool> pool;
    std::lock_guard<std::mutex> lock(mutex);
    if (!pool) {
        pool = unwrap(::arrow::internal::ThreadPool::MakeEternal(static_cast<int>(threads)), path,
                "cannot create thread pool");
    } else if (pool->GetCapacity() < static_cast<int>(threads)) {
        check(pool->SetCapacity(static_cast<int>(threads)), path, "cannot resize thread pool");
    }
    return pool.get();
}

struct PreparedBatchImpl final : public PreparedBatch {
    std::shared_ptr<arrow::RecordBatch> batch;
};

class WriterImpl final : public Writer {
public:
    WriterImpl(const std::string& path, const std::vector<ColumnSpec>& columns, unsigned domainBits,
            const WriterOptions& options)
            : path(path), columns(columns), domainBits(domainBits) {
        if (domainBits != 32 && domainBits != 64) {
            fail(path, "unsupported RAM domain size " + std::to_string(domainBits));
        }
        if (options.rowGroupSize <= 0) {
            fail(path, "row group size must be positive");
        }
        const bool wide = domainBits == 64;

        arrow::FieldVector fields;
        for (const auto& column : columns) {
            std::shared_ptr<arrow::DataType> type;
            switch (column.kind) {
                case ColumnKind::Signed: type = wide ? arrow::int64() : arrow::int32(); break;
                case ColumnKind::Unsigned: type = wide ? arrow::uint64() : arrow::uint32(); break;
                case ColumnKind::Float: type = wide ? arrow::float64() : arrow::float32(); break;
                case ColumnKind::Symbol: type = arrow::utf8(); break;
            }
            fields.push_back(arrow::field(column.name, type, /* nullable */ false));
        }
        if (columns.empty()) {
            fields.push_back(arrow::field(NULLARY_COLUMN, arrow::boolean(), false));
        }
        schema = arrow::schema(fields);

        parquet::WriterProperties::Builder builder;
        builder.compression(parseCompression(path, options.compression));
        if (options.hasCompressionLevel) {
            builder.compression_level(options.compressionLevel);
        }
        builder.max_row_group_length(options.rowGroupSize);
        if (options.dictionary) {
            builder.enable_dictionary();
        } else {
            builder.disable_dictionary();
        }
        const auto properties = builder.build();

        sink = unwrap(arrow::io::FileOutputStream::Open(path), path, "cannot open for writing");
        std::shared_ptr<parquet::ArrowWriterProperties> arrowProperties =
                parquet::default_arrow_writer_properties();
        if (options.threads > 1) {
            parquet::ArrowWriterProperties::Builder arrowBuilder;
            arrowBuilder.set_use_threads(true);
            arrowBuilder.set_executor(writerExecutor(path, options.threads));
            arrowProperties = arrowBuilder.build();
        }
        fileWriter = unwrap(parquet::arrow::FileWriter::Open(*schema, arrow::default_memory_pool(), sink,
                                    properties, arrowProperties),
                path, "cannot create Parquet writer");
    }

    ~WriterImpl() override {
        // close() reports errors; this is only a safety net if it was never called.
        if (!closed) {
            try {
                close();
            } catch (...) {
            }
        }
    }

    void write(const std::int32_t* data, std::size_t rows, std::size_t stride,
            const std::function<const std::string&(std::int32_t)>& decode) override {
        if (domainBits != 32) {
            fail(path, "writer opened for 64-bit domain but called with 32-bit tuples");
        }
        writeImpl(data, rows, stride, decode);
    }

    void write(const std::int64_t* data, std::size_t rows, std::size_t stride,
            const std::function<const std::string&(std::int64_t)>& decode) override {
        if (domainBits != 64) {
            fail(path, "writer opened for 32-bit domain but called with 64-bit tuples");
        }
        writeImpl(data, rows, stride, decode);
    }

    std::shared_ptr<PreparedBatch> prepare(const std::int32_t* data, std::size_t rows, std::size_t stride,
            const std::function<const std::string&(std::int32_t)>& decode) override {
        if (domainBits != 32) {
            fail(path, "writer opened for 64-bit domain but called with 32-bit tuples");
        }
        auto prepared = std::make_shared<PreparedBatchImpl>();
        prepared->batch = buildBatch(data, rows, stride, decode);
        return prepared;
    }

    std::shared_ptr<PreparedBatch> prepare(const std::int64_t* data, std::size_t rows, std::size_t stride,
            const std::function<const std::string&(std::int64_t)>& decode) override {
        if (domainBits != 64) {
            fail(path, "writer opened for 32-bit domain but called with 64-bit tuples");
        }
        auto prepared = std::make_shared<PreparedBatchImpl>();
        prepared->batch = buildBatch(data, rows, stride, decode);
        return prepared;
    }

    std::shared_ptr<PreparedBatch> prepare(const std::int32_t* data, std::size_t rows, std::size_t stride,
            const std::function<const std::string&(std::int32_t)>& decode,
            std::vector<TextColumn>&& text) override {
        if (domainBits != 32) {
            fail(path, "writer opened for 64-bit domain but called with 32-bit tuples");
        }
        auto prepared = std::make_shared<PreparedBatchImpl>();
        prepared->batch = buildBatch(data, rows, stride, decode, &text);
        return prepared;
    }

    std::shared_ptr<PreparedBatch> prepare(const std::int64_t* data, std::size_t rows, std::size_t stride,
            const std::function<const std::string&(std::int64_t)>& decode,
            std::vector<TextColumn>&& text) override {
        if (domainBits != 64) {
            fail(path, "writer opened for 32-bit domain but called with 64-bit tuples");
        }
        auto prepared = std::make_shared<PreparedBatchImpl>();
        prepared->batch = buildBatch(data, rows, stride, decode, &text);
        return prepared;
    }

    void writePrepared(const std::shared_ptr<PreparedBatch>& prepared) override {
        if (closed) {
            fail(path, "write after close");
        }
        const auto* impl = dynamic_cast<const PreparedBatchImpl*>(prepared.get());
        if (impl == nullptr) {
            fail(path, "invalid prepared batch");
        }
        if (impl->batch) {
            check(fileWriter->WriteRecordBatch(*impl->batch), path, "write error");
        }
    }

    void close() override {
        if (closed) {
            return;
        }
        closed = true;
        check(fileWriter->Close(), path, "cannot finish file");
        check(sink->Close(), path, "cannot close file");
    }

private:
    template <typename ArrowType, typename Dom, typename Convert>
    std::shared_ptr<arrow::Array> numericColumn(
            const Dom* data, std::size_t rows, std::size_t stride, std::size_t c, Convert convert) const {
        using T = typename ArrowType::c_type;
        auto buffer = unwrap(
                arrow::AllocateBuffer(static_cast<std::int64_t>(rows * sizeof(T))), path, "out of memory");
        T* values = reinterpret_cast<T*>(buffer->mutable_data());
        for (std::size_t i = 0; i < rows; ++i) {
            values[i] = convert(data[i * stride + c]);
        }
        return std::make_shared<arrow::NumericArray<ArrowType>>(
                static_cast<std::int64_t>(rows), std::shared_ptr<arrow::Buffer>(std::move(buffer)));
    }

    template <typename Dom>
    void writeImpl(const Dom* data, std::size_t rows, std::size_t stride,
            const std::function<const std::string&(Dom)>& decode) {
        if (closed) {
            fail(path, "write after close");
        }
        const auto batch = buildBatch(data, rows, stride, decode);
        if (batch) {
            check(fileWriter->WriteRecordBatch(*batch), path, "write error");
        }
    }

    /** Convert tuples to an Arrow record batch (nullptr if rows == 0). Does not touch the file. */
    template <typename Dom>
    std::shared_ptr<arrow::RecordBatch> buildBatch(const Dom* data, std::size_t rows, std::size_t stride,
            const std::function<const std::string&(Dom)>& decode, std::vector<TextColumn>* text = nullptr) const {
        if (rows == 0) {
            return nullptr;
        }
        // columns given as text (TextColumn): index into *text, or -1
        std::vector<int> textOf(columns.size(), -1);
        if (text != nullptr) {
            for (std::size_t k = 0; k < text->size(); ++k) {
                const TextColumn& t = (*text)[k];
                if (t.column >= columns.size() || columns[t.column].kind != ColumnKind::Symbol) {
                    fail(path, "text given for a column that is not a string column");
                }
                if (t.offsets.size() != rows + 1 || t.offsets.front() != 0 ||
                        static_cast<std::size_t>(t.offsets.back()) != t.chars.size()) {
                    fail(path, "malformed text of column '" + columns[t.column].name + "'");
                }
                textOf[t.column] = static_cast<int>(k);
            }
        }
        using UDom = std::make_unsigned_t<Dom>;
        using FDom = std::conditional_t<sizeof(Dom) == 8, double, float>;

        arrow::ArrayVector arrays;
        if (columns.empty()) {
            arrow::BooleanBuilder builder;
            check(builder.AppendValues(static_cast<std::int64_t>(rows), true), path, "cannot build column");
            arrays.push_back(unwrap(builder.Finish(), path, "cannot build column"));
        }
        for (std::size_t c = 0; c < columns.size(); ++c) {
            switch (columns[c].kind) {
                case ColumnKind::Signed:
                    if constexpr (sizeof(Dom) == 8) {
                        arrays.push_back(numericColumn<arrow::Int64Type>(
                                data, rows, stride, c, [](Dom v) { return v; }));
                    } else {
                        arrays.push_back(numericColumn<arrow::Int32Type>(
                                data, rows, stride, c, [](Dom v) { return v; }));
                    }
                    break;
                case ColumnKind::Unsigned:
                    if constexpr (sizeof(Dom) == 8) {
                        arrays.push_back(numericColumn<arrow::UInt64Type>(
                                data, rows, stride, c, [](Dom v) { return std::bit_cast<UDom>(v); }));
                    } else {
                        arrays.push_back(numericColumn<arrow::UInt32Type>(
                                data, rows, stride, c, [](Dom v) { return std::bit_cast<UDom>(v); }));
                    }
                    break;
                case ColumnKind::Float:
                    if constexpr (sizeof(Dom) == 8) {
                        arrays.push_back(numericColumn<arrow::DoubleType>(
                                data, rows, stride, c, [](Dom v) { return std::bit_cast<FDom>(v); }));
                    } else {
                        arrays.push_back(numericColumn<arrow::FloatType>(
                                data, rows, stride, c, [](Dom v) { return std::bit_cast<FDom>(v); }));
                    }
                    break;
                case ColumnKind::Symbol: {
                    if (textOf[c] >= 0) {
                        TextColumn& t = (*text)[static_cast<std::size_t>(textOf[c])];
                        auto offsets = arrow::Buffer::FromVector(std::move(t.offsets));
                        auto chars = arrow::Buffer::FromString(std::move(t.chars));
                        arrays.push_back(std::make_shared<arrow::StringArray>(
                                static_cast<std::int64_t>(rows), std::move(offsets), std::move(chars)));
                        break;
                    }
                    arrow::StringBuilder builder;
                    check(builder.Reserve(static_cast<std::int64_t>(rows)), path, "out of memory");
                    for (std::size_t i = 0; i < rows; ++i) {
                        const std::string& s = decode(data[i * stride + c]);
                        check(builder.Append(s.data(), static_cast<std::int32_t>(s.size())), path,
                                "cannot build column '" + columns[c].name + "'");
                    }
                    arrays.push_back(unwrap(builder.Finish(), path, "cannot build column"));
                    break;
                }
            }
        }
        return arrow::RecordBatch::Make(schema, static_cast<std::int64_t>(rows), arrays);
    }

    const std::string path;
    const std::vector<ColumnSpec> columns;
    const unsigned domainBits;
    std::shared_ptr<arrow::Schema> schema;
    std::shared_ptr<arrow::io::FileOutputStream> sink;
    std::unique_ptr<parquet::arrow::FileWriter> fileWriter;
    bool closed = false;
};

}  // namespace

namespace {
/**
 * Create Arrow's type singletons once, under std::call_once, before readers and writers
 * on several threads use them (Arrow creates them lazily; ThreadSanitizer cannot see the
 * synchronisation inside the uninstrumented Arrow library and reports a race).
 */
void createArrowTypes() {
    static std::once_flag once;
    std::call_once(once, []() {
        (void)arrow::int8(), (void)arrow::int16(), (void)arrow::int32(), (void)arrow::int64();
        (void)arrow::uint8(), (void)arrow::uint16(), (void)arrow::uint32(), (void)arrow::uint64();
        (void)arrow::float32(), (void)arrow::float64(), (void)arrow::boolean();
        (void)arrow::utf8(), (void)arrow::large_utf8(), (void)arrow::binary(), (void)arrow::large_binary();
    });
}
}  // namespace

std::unique_ptr<Reader> openReader(const std::string& path, const std::vector<ColumnSpec>& columns,
        unsigned domainBits, const ReaderOptions& options) {
    createArrowTypes();
    try {
        return std::make_unique<ReaderImpl>(path, columns, domainBits, options);
    } catch (const parquet::ParquetException& e) {
        fail(path, e.what());
    }
}

std::unique_ptr<Writer> openWriter(const std::string& path, const std::vector<ColumnSpec>& columns,
        unsigned domainBits, const WriterOptions& options) {
    createArrowTypes();
    try {
        return std::make_unique<WriterImpl>(path, columns, domainBits, options);
    } catch (const parquet::ParquetException& e) {
        fail(path, e.what());
    }
}

}  // namespace parquetio
}  // namespace souffle
