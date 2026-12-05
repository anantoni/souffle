# Apache Parquet input and output (`IO=parquet`)

This branch adds an optional `parquet` IO type to Soufflé. Relations can be
read from and written to Apache Parquet files in the interpreter and in
compiled mode (`souffle -o`, `-c`, `-C`). It is off by default; when
`SOUFFLE_USE_PARQUET` is `OFF` the build and behaviour are unchanged.

Loading and writing (CSV and Parquet) can run on several IO threads with
`--io-jobs=N`: see [parallel-io.md](parallel-io.md).

## Syntax

```
.decl Edge(src:number, dst:number, label:symbol)
.input Edge(IO=parquet)                              // reads <fact-dir>/Edge.parquet
.input Edge(IO=parquet, filename="edges.parquet")    // relative to -F, or absolute
.output Edge(IO=parquet)                             // writes <output-dir>/Edge.parquet
.output Edge(IO=parquet, compression=zstd, row_group_size=262144)
```

As with CSV, a relative `filename` is resolved against `-F` (input) or `-D`
(output), and the default file name is `<relation>.parquet`. With `-w`, a
missing input file is read as an empty relation (same as CSV). `-D-` still
sends all outputs to stdout as text. Soufflé has no command-line switch to
change the default IO type of all relations, so a program must say
`IO=parquet` on each directive it wants in Parquet.

### Parameters

| Parameter | Applies to | Default | Meaning |
|---|---|---|---|
| `filename` | input, output | `<relation>.parquet` | file path |
| `compression` | output | `snappy` | `none`, `snappy`, `zstd` (also `gzip`, `lz4`, `brotli` if the Arrow build has them) |
| `compression_level` | output | codec default | codec level, e.g. 1-22 for zstd |
| `row_group_size` | output | 1048576 | maximum rows per row group |
| `dictionary` | output | `true` | dictionary-encode columns; Parquet falls back to plain encoding per column chunk when the dictionary grows past 1 MiB |
| `check_names` | input | `true` | require file column names to equal the attribute names |
| `threads` | input | `true` | decode the columns of a row group in parallel |
| `batch_size` | input | 65536 | rows decoded per batch |
| `prebuffer` | input | `true` | fetch a row group's column chunks with one read |

## Type mapping

| Soufflé type | written as (32-bit build) | written as (64-bit build, `SOUFFLE_DOMAIN_64BIT`) | accepted on read |
|---|---|---|---|
| `number` and subtypes | INT32 | INT64 | any signed or unsigned integer column; each value is range-checked |
| `unsigned` and subtypes | INT32 annotated UINT_32 | INT64 annotated UINT_64 | any integer column; negative or too large values are an error |
| `float` and subtypes | FLOAT | DOUBLE | FLOAT or DOUBLE (converted to the build's float width) |
| `symbol` and subtypes | BYTE_ARRAY, UTF-8 (dictionary-encoded) | same | UTF-8 strings, binary, large strings, dictionary-encoded strings |
| records, ADTs | refused with an error | | refused with an error |
| nullary relation | one BOOLEAN column `__souffle_nullary`, 1 row if the relation holds, 0 rows otherwise | same | that layout or a file with no columns (any row = true) |

Columns are written non-nullable and are named after the attributes. On
read, columns are matched to attributes by position. The number of columns
must equal the arity. Names must match unless `check_names=false`. Types must
be compatible as in the table. Null values are an error, because Soufflé
relations cannot hold nulls. Every error names the file and the column, for
example:

```
Error loading Sym data: Parquet file data/Sym.parquet: column 1 'x' has type string but attribute 'x' has Soufflé type number (signed integer)
```

Reading streams one row group at a time, in record batches of `batch_size`
rows. Symbol columns that are dictionary-encoded in every row group are
interned into the symbol table once per distinct dictionary value. Writing
buffers up to 65536 tuples, converts them to an Arrow record batch and
appends it to the current row group.

## Building

Soufflé needs Apache Arrow C++ with Parquet (tested with Arrow 26.0.1). Arrow
needs a C++20 compiler. All Arrow code is in one file,
`src/parquet/ParquetIO.cpp`, built as C++20 into the static library
`libsouffle_parquet.a`. Soufflé and the C++ it generates still build as
C++17 and see only the small interface in `souffle/io/ParquetIO.h`.

```
cmake -S . -B build -DSOUFFLE_USE_PARQUET=ON \
      -DArrow_DIR=<arrow-prefix>/lib/cmake/Arrow \
      -DParquet_DIR=<arrow-prefix>/lib/cmake/Parquet
cmake --build build -j
```

`souffle --version` lists `parquet` under "Options enabled". In compiled
mode, `souffle-compile.py` links `libsouffle_parquet.a` (from the build tree,
or `<prefix>/lib` after `cmake --install`) together with `libparquet` and
`libarrow`, and adds an rpath to the Arrow library directory.

### How Arrow was installed for development (no root)

On the development machine (Ubuntu, g++ 15, CMake 4.2), Arrow 26.0.1 was built
from the release source with only Parquet, Snappy and Zstd, with all
third-party dependencies bundled. The result is `libarrow.so` and
`libparquet.so`, which depend only on the C/C++ runtime (25 MB installed).

```
P=$HOME/souffle-parquet/arrow-install
curl -LO https://archive.apache.org/dist/arrow/arrow-26.0.1/apache-arrow-26.0.1.tar.gz
curl -LO https://archive.apache.org/dist/arrow/arrow-26.0.1/apache-arrow-26.0.1.tar.gz.sha512
sha512sum -c apache-arrow-26.0.1.tar.gz.sha512 && tar xzf apache-arrow-26.0.1.tar.gz
cmake -S apache-arrow-26.0.1/cpp -B arrow-build -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=$P -DCMAKE_INSTALL_LIBDIR=lib \
  -DARROW_DEPENDENCY_SOURCE=BUNDLED -DARROW_BUILD_SHARED=ON -DARROW_BUILD_STATIC=OFF \
  -DARROW_PARQUET=ON -DPARQUET_REQUIRE_ENCRYPTION=OFF \
  -DARROW_WITH_SNAPPY=ON -DARROW_WITH_ZSTD=ON -DARROW_WITH_LZ4=OFF \
  -DARROW_WITH_ZLIB=OFF -DARROW_WITH_BROTLI=OFF \
  -DARROW_JEMALLOC=OFF -DARROW_MIMALLOC=OFF -DARROW_COMPUTE=OFF -DARROW_CSV=OFF \
  -DARROW_JSON=OFF -DARROW_FILESYSTEM=OFF -DARROW_IPC=ON \
  -DARROW_BUILD_TESTS=OFF -DARROW_BUILD_UTILITIES=OFF
cmake --build arrow-build -j32 && cmake --install arrow-build
```

On the development server (AMD EPYC 9555) the Arrow configure took about 17 s and the
build plus install under one minute with 32 jobs.

A conda-forge environment (`micromamba create -c conda-forge libarrow
libparquet`) also works for compiling. It is not recommended for running:
the environment's `lib/` directory also holds its own `libstdc++`, `libgomp`,
`libz` and `libncurses`, and the rpath Soufflé needs for Arrow makes the
`souffle` binary and compiled programs pick those up instead of the system
ones. CMake warns about this ("Cannot generate a safe runtime search path").

## Tests

With `SOUFFLE_USE_PARQUET=ON`, `ctest -L parquet` runs `tests/parquet`.
Each case runs in interpreted and compiled (`-c`) mode:

- `roundtrip_<codec>_<rows-per-group>`: every primitive type, negative
  numbers and integer limits, unsigned maximum, floats, Unicode and special
  characters in symbols, symbol/number subtypes, an empty relation, true and
  false nullary relations. Soufflé writes each relation as Parquet and CSV,
  then reads the Parquet back and the CSV outputs must be equal. Codecs:
  none, snappy, zstd, plus zstd with 7-row row groups (many row groups).
- `large_<codec>`: the same round trip for a relation of 1,000,000 tuples.
- `csv_equivalence_<test>`: an existing `tests/evaluation` test runs with
  its CSV facts, its input relations are converted to Parquet, and the
  program runs again reading Parquet. All outputs must be equal. Tests:
  access1, aggregates2, independent_body1, magic_circuit_sat, magic_dfa,
  magic_samegen, sum-aggregate.
- `errors`: wrong type, wrong name, `check_names=false`, wrong arity, float
  read as number, record and ADT attributes, missing file with and without
  `-w`, unknown codec, bad `row_group_size`, a non-Parquet file, an
  unwritable output path.
- `interop`: files written by pyarrow (`tests/parquet/fixtures`, made by
  `make_fixtures.py`): int64, uint8, double, plain and large strings,
  several row groups, zstd; nulls are rejected; 64-bit values are rejected
  by a 32-bit build; negative values are rejected for `unsigned`.
