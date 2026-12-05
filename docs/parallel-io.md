# Parallel loading and writing of relations (`--io-jobs`)

This branch lets Soufflé load input relations and write output relations on a
pool of IO threads, separate from the evaluation threads of `-j`. It works for
`IO=file` (CSV, also gzip) and `IO=parquet`, in the interpreter and in
compiled programs (`-o`, `-c`). With one IO thread (the default) nothing
changes.

## Usage

```
souffle -j8 --io-jobs=16 -F facts -D out program.dl     # interpreter
souffle -j8 --io-jobs=16 -o analysis program.dl         # compiled; the value is the binary's default
./analysis -j8 --io-jobs=16 -F facts -D out             # compiled binaries take --io-jobs too
SOUFFLE_IO_JOBS=16 ./analysis -F facts -D out            # default when no --io-jobs is given
```

Precedence: `--io-jobs` of the binary > `--io-jobs` given to `souffle` when
compiling > `SOUFFLE_IO_JOBS` > 1. Without OpenMP the symbol table is not
thread-safe and IO always runs on one thread. Embedded programs
(`SouffleProgram`) have `setNumIOJobs(n)`.

`SOUFFLE_IO_STATS=1` prints one line of timing totals at the end of a run:

```
io-stats: io-jobs=16 loads=85 load-busy=... load-wait=... loads-done-at=... stores=37 store-busy=... store-wait=... final-wait=... total=...
```

- `load-wait`: time evaluation waited for loads (the load time on the critical path);
- `loads-done-at`: seconds from the start until the last load finished;
- `store-wait` + `final-wait`: time evaluation waited for stores (before a relation
  is cleared, and at the end of the program);
- `*-busy`: summed time of the load/store tasks.

`SOUFFLE_IO_STATS=2` also lists the five slowest loads.

`SOUFFLE_IO_BLOCKS=0` turns off parallelism inside one relation (see below),
for measurements.

## What runs in parallel

Loads. At program start every eligible `.input` is queued on the IO pool,
biggest input file first (`SOUFFLE_IO_ORDER=program`: program order). Inputs are loaded concurrently with each other and with
evaluation. When evaluation reaches a load statement it only waits for that
relation. A load is eligible if its IO type is `file` or `parquet` and its
file is not written by a `.output` of the same program (other IO types,
`stdin` and `sqlite` for example, load as before).

Stores. An eligible `.output` (IO type `file` or `parquet`) is queued on the
IO pool and evaluation goes on. A relation is read by later strata only, so
the store can run alongside them. Before a relation is cleared, swapped or
loaded again, the statement waits for its pending store. All stores are
joined before the program ends. Stores to the same file keep program order.
`stdout`, `printsize`, `sqlite` and `json` outputs run as before.

Inside one relation (blocks). The thread that loads or writes a relation
splits it into blocks that the other IO threads process in parallel:

- CSV input (without `rfc4180`, where a line is always one record): the file
  is cut into 4 MB blocks of whole lines, the blocks are parsed in parallel,
  and each block task inserts its tuples (relations support concurrent
  insertion; `SOUFFLE_IO_INSERT=ordered` inserts in file order on one thread);
- Parquet input: record batches are decoded by Arrow (`threads=true` as
  before) and converted to tuples in parallel (inserted as for CSV); each
  dictionary is interned once, in chunks shared by the threads that need it
  (`SOUFFLE_PARQUET_DICT=lazy`: each thread interns the values it meets);
- CSV output: 65536-tuple blocks are formatted to text in parallel and written
  in order;
- Parquet output: 65536-tuple batches are converted to Arrow arrays in
  parallel and written in order; the columns of a batch are encoded and
  compressed on an Arrow pool of `io-jobs` threads (`use_threads`).

## Symbol table

Loading is mostly symbol interning. IO threads use their own lanes of the
concurrent symbol and record tables, after the lanes of the evaluation threads.
Two changes make concurrent interning scale (they also speed up one thread):

- a lookup of a symbol that is already present no longer writes shared
  memory (before, every lookup wrote the lane's reserved slot, and the slots
  of different lanes share cache lines);
- the hash of each symbol is stored in its node: lookups compare it before
  comparing strings, and growing the table no longer rehashes the strings.

`SOUFFLE_SYMBOL_RESERVE=N` presizes the table for N symbols before parallel
loading (optional; it removes the remaining table growth).

## Results and errors

Relations hold the same tuples as with one IO thread. Symbol ids may differ
between runs (symbols are interned in a different order), so the order of
the lines of an output file can differ when the relation has symbol columns:
outputs are equal as sets of rows, not byte for byte. Relations without
symbol columns, and the order inside one written relation, are unchanged:
blocks are written in order, so a relation with the same contents and ids is
written byte for byte as before.

Errors are reported with the same messages and exit code as before. A load
error is reported when evaluation reaches that load. A store error is reported
at the next IO statement, wait or the end of the program; outputs written by
stores that ran meanwhile may exist (with one IO thread they would not have
been written).

Profiling (`--profile`): load and store times of a relation are the times
the evaluation waited for it, not the time of the work.

## Tests

`ctest -L parallel_io` (tests/parallel_io): each case runs with `--io-jobs=1`
and with 4 and 16 IO threads, interpreted and compiled, and compares outputs
and error messages: 60 relations in and out (two with several blocks), empty
and nullary relations, headers, `rfc4180` with multi-line fields, delimiters,
gzip, printsize, several stores to one file, load and store errors, option
checks, `SOUFFLE_IO_JOBS`, `--io-jobs` of compiled binaries, Parquet in and out.
`PARALLEL_IO_TEST_EVAL_JOBS=1` runs them without OpenMP (for ThreadSanitizer).
The whole suite can be run with the option forced on:
`SOUFFLE_IO_JOBS=8 ctest`.

## Measurements (Doop, context-insensitive, compiled, `-j8`)

Server ursa (2x AMD EPYC 9555, 256 threads), shared with another job during
the runs (load average 15-90), one run per cell, so differences under about
10% are noise. Facts and analysis from Doop runs on DaCapo 2006 antlr and
chart (CSV, Parquet snappy, Parquet zstd). Seconds that evaluation waited:
load = waiting for inputs (with one IO thread: all loading), write = waiting
for outputs (with one IO thread: all writing). Wall = whole run.

| bench | format | io-jobs 1: load / write / wall | 4 | 8 | 16 | 32 |
|---|---|---|---|---|---|---|
| antlr | CSV | 15.2 / 4.4 / 70.3 | 7.7 / 0.0 / 50.9 | 4.7 / 0.0 / 49.4 | 2.8 / 0.0 / 49.4 | 2.7 / 0.0 / 55.1 |
| antlr | Parquet snappy | 11.9 / 3.8 / 56.3 | 5.4 / 0.1 / 48.2 | 4.5 / 0.1 / 51.3 | 2.7 / 0.0 / 51.6 | 2.1 / 0.1 / 54.4 |
| antlr | Parquet zstd | 12.0 / 4.0 / 58.0 | 4.9 / 0.1 / 47.5 | 4.0 / 0.0 / 48.0 | 2.4 / 0.0 / 49.0 | 2.0 / 0.0 / 50.8 |
| chart | CSV | 15.6 / 8.7 / 92.3 | 6.9 / 0.1 / 80.0 | 5.2 / 0.1 / 81.5 | 3.2 / 0.1 / 75.1 | 2.6 / 0.2 / 78.7 |
| chart | Parquet snappy | 12.3 / 8.3 / 89.3 | 5.9 / 0.2 / 75.9 | 5.1 / 0.4 / 74.9 | 3.3 / 0.5 / 78.4 | 2.9 / 0.4 / 80.5 |
| chart | Parquet zstd | 12.8 / 8.5 / 85.5 | 6.0 / 0.3 / 84.3 | 5.5 / 0.4 / 74.2 | 3.5 / 0.4 / 79.0 | 2.7 / 0.5 / 88.3 |

Outputs of every run with io-jobs > 1 equal those with io-jobs = 1 as sets of
rows (37 output relations each; 18.6M rows for antlr, 41.4M for chart).
Scripts and raw results: `~/pio/bench` on ursa (`run-all.sh`, `results.tsv`,
`cmp.tsv`); `~/pio/alfresco.sh` runs the same on alfresco.

### Load changes measured one at a time (io-jobs 16)

Pinned to 32 idle cores (`taskset -c 32-63`), `-j8`, two runs each, seconds
evaluation waited for loads (each change is added to the previous one):

| bench | format | before | + biggest first | + one interning per dictionary | + insertion in block tasks |
|---|---|---|---|---|---|
| antlr | CSV | 2.30, 2.39 | 2.04, 2.38 | (no dictionaries) | 2.31, 2.43 |
| antlr | Parquet snappy | 2.29, 2.15 | 2.25, 2.20 | 2.25, 2.27 | 2.26, 2.31 |
| chart | CSV | 2.74, 2.58 | 2.79, 2.74 | (no dictionaries) | 2.82, 2.83 |
| chart | Parquet snappy | 2.64, 2.75 | 2.50, 2.61 | 2.54 | 2.57 |

None of the three changes moves the load wait beyond run-to-run noise
(about 0.2 s). Inserting all 1.38M AssignLocal tuples into its B-tree takes
0.07 s on one thread (0.013 s from 8 threads; sort + bulk load 0.027 s), so
insertion was never the bottleneck. Stack samples during loading show the IO
threads almost always inside symbol-table lookups: the remaining limit is
the shared symbol table itself (hash lookups that miss the cache).
Presizing it (`SOUFFLE_SYMBOL_RESERVE=16000000`, antlr CSV) lowers the wait
from 2.45 / 2.27 s to 1.93 / 2.06 s. The three changes are kept: they do
not cost time, and they help when one input dominates.
