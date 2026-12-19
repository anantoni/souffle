# Parallel loading and writing of relations (`--io-jobs`)

This branch lets Soufflé load input relations and write output relations on a
pool of IO threads, separate from the evaluation threads of `-j`. It works for
`IO=file` (CSV, also gzip) and `IO=parquet`, in the interpreter and in
compiled programs (`-o`, `-c`). Since release1 the default number of IO
threads is the number of evaluation threads (`-j`); with one IO thread
(`--io-jobs=1`, or `-j1`) nothing changes.

## Usage

```
souffle -j8 --io-jobs=16 -F facts -D out program.dl     # interpreter
souffle -j8 --io-jobs=16 -o analysis program.dl         # compiled; the value is the binary's default
./analysis -j8 --io-jobs=16 -F facts -D out             # compiled binaries take --io-jobs too
SOUFFLE_IO_JOBS=16 ./analysis -F facts -D out            # default when no --io-jobs is given
```

Precedence: `--io-jobs` of the binary > `--io-jobs` given to `souffle` when
compiling > `SOUFFLE_IO_JOBS` > the number of evaluation threads (`-j`;
before release1: 1). Without OpenMP the symbol table is not
thread-safe and IO always runs on one thread. Embedded programs
(`SouffleProgram`) have `setNumIOJobs(n)`.

The number of IO threads is at most the number of CPUs in the process's
affinity mask (`taskset`, cgroup cpusets), but at least 2 when more were asked
for (2 threads keep the sorted symbol ids): more IO threads than CPUs only take
turns on the same CPUs. `SOUFFLE_IO_JOBS_CAP=0` turns this cap off.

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
`stdin` and `sqlite` for example, load as before). Only the first load of a
relation is queued: a relation with several `.input` statements gets its
later loads at their statements, one after the other, because a load into an
empty relation bulk loads it and two concurrent loads into one relation are
not safe.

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
  and the tuples are inserted in file order (`SOUFFLE_IO_INSERT=parallel`: each
  block task inserts its own tuples; no faster, see below);
- Parquet input: record batches are decoded by Arrow (`threads=true` as
  before) and converted to tuples in parallel (inserted as for CSV); each
  dictionary is interned once, in chunks shared by the threads that need it
  (`SOUFFLE_PARQUET_DICT=lazy`: each thread interns the values it meets);
- CSV output: 65536-tuple blocks are formatted to text in parallel and written
  in order;
- Parquet output: 65536-tuple batches are converted to Arrow arrays in
  parallel and written in order; the columns of a batch are encoded and
  compressed on an Arrow pool of `io-jobs` threads (`use_threads`).

Memory of blocks. All block loads and stores of a run share one limit on the
bytes of their blocks in flight (read or copied, being parsed or formatted,
waiting to be inserted or written): `SOUFFLE_IO_BLOCK_BUDGET_MB` (default 256;
0 = no shared limit). Each load or store may always keep two blocks; beyond
that a load first inserts its own oldest block and a store waits for its
writer. Before, each load and store kept up to 2 x io-jobs + 2 blocks, so the
loads at the start held several GB of 4 MB blocks, and one output with long
symbols (65536 rows of 560 bytes, 37 MB per block) held over 1 GB of text. A
CSV block's text is reserved from the largest row size of the blocks formatted
so far (`SOUFFLE_IO_FORMAT_RESERVE=fixed`: 16 characters per value, as before;
wider rows then grow the text by doubling).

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

## Symbol ids: sorted interning

Symbol ids affect evaluation speed: relations are B-trees ordered by id, so
ids that keep related symbols close make evaluation faster. With one IO
thread, ids follow load order. When several threads intern at once, ids
follow thread timing, and evaluation got 4-10% slower (measured below).

So with io-jobs > 1, Soufflé first reads all queued inputs once, only
collecting their symbols, sorts them (byte order, `LC_ALL=C`; parallel sample
sort) and gives them consecutive ids in that order, in parallel, each at its
sorted position. The loads that follow only look symbols up. Ids are then
deterministic (the same in every run, whatever the thread timing) and sorted,
which made evaluation faster than with one IO thread. The extra pass costs
2.5-6 s of loading on these benchmarks and was repaid in every case.
`SOUFFLE_IO_INTERN=arrival` turns it off (ids in arrival order). Inputs with
record or ADT columns turn it off for the run.

The collecting pass is lock-free (`ShardedSymbolCollector` in `AsyncIO.h`):
the readers share one table of chained buckets sized from the input bytes, a
new symbol is pushed onto its bucket with one compare-and-swap, its bytes and
hash go into an arena of the reading thread, and a small per-thread cache
skips repeats. Sorting and inserting run on a team of one thread per
`SOUFFLE_PREINTERN_GRAIN` symbols (default 200000, at most the IO threads):
each team thread takes the symbols of its own range of buckets, and the insert
reuses the hash from the collector and counts the table size once at the end.
Before, a locked collector (4096 mutex shards) hashed every symbol up to four
times, and all IO threads inserted while updating one shared counter: on 64
threads the insert took as long as on 16. `SOUFFLE_PREINTERN=locked` (or
compile-time `-DSOUFFLE_PREINTERN_SHARDED=0`) keeps the old collector. Ids are
the same either way. `SOUFFLE_IO_STATS=1` prints the pass's time, process CPU
and team size.

## Big outputs

- `SOUFFLE_IO_STATS=2` also prints, for each write of a million rows or more,
  where the time went: `io-stats: write NAME rows= blocks= bytes= total=
  produce= (blocked) format-cpu= writer: write= (GB/s) wait-format=
  wait-queue=`, and for streamed outputs `io-stats: stream NAME rows= bytes=
  appends= copy= write= close-wait= open=`.
- CSV blocks are formatted without iostreams (`SOUFFLE_IO_FAST_FORMAT=0`: as
  before). Same text; floats, ADTs and `rfc4180` keep the old formatter.
- Compiled programs write an output relation computed by a fixpoint loop while
  the loop runs, round by round, instead of after its stratum
  (`SOUFFLE_STREAM_OUTPUT=0`: after the stratum, as before). Only for
  relations with a record or ADT column (their row order already depends on
  thread timing) and with more than one evaluation thread; the rows are the
  same, in the order they were found. CSV files (not compressed) and Parquet
  files are streamed (docs/parquet.md, Streamed output). At most `SOUFFLE_STREAM_WINDOW` (4)
  blocks of a stream are formatted at once while evaluation runs, and pages
  more than 48 GiB behind the end of a streamed file are dropped from the page
  cache (`SOUFFLE_STREAM_CACHE=lag`; `sync`, `keep`). `souffle
  --no-stream-outputs` leaves the code out. `SOUFFLE_IO_NICE=n` sets the nice
  value of the IO threads. See docs/parallel-eval.md, item 8.

## Results and errors

Relations hold the same tuples as with one IO thread. Symbol ids may differ
between runs (symbols are interned in a different order), so the order of
the lines of an output file can differ when the relation has symbol columns:
outputs are equal as sets of rows, not byte for byte. Relations without
symbol columns, and the order inside one written relation, are unchanged:
blocks are written in order, so a relation with the same contents and ids is
written byte for byte as before. A streamed output (see above) is written in the
order its rows were found.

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
gzip, printsize, several stores to one file, several loads into one relation, load and store errors, option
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
not cost time, and they help when one input dominates; insertion from the
block tasks is off by default (`SOUFFLE_IO_INSERT=parallel`) since it gave
nothing and the B-tree's optimistic locking is reported by ThreadSanitizer.

### Evaluation time and symbol order (Doop, `-j8`, io-jobs 16)

Pinned to cores 32-63, `OMP_WAIT_POLICY=passive`, `--stats none`, CSV facts.
compute = total - load wait - write wait. Medians of 3 runs where marked (3),
else 1 run. gen = facts as Doop wrote them; sortedfacts = every facts file
`LC_ALL=C sort`ed; sortedintern = generated facts with sorted interning (now
the default for io-jobs > 1; the gen-io16 runs used arrival order).
Every io-jobs 16 output equals the io-jobs 1 output (row sets; fingerprints
of all output files for the big runs).

| app, analysis | gen io1: total / compute | sortedfacts io1 | gen io16 (arrival ids) | sortedfacts io16 (arrival ids) | sortedintern io16 |
|---|---|---|---|---|---|
| eclipse CI | 137.7 / 107.1 (3) | 135.8 / 106.1 (3) | 118.7 / 115.2 | 113.2 / 110.0 (3) | 111.7 / 104.4 (3) |
| eclipse 1obj | 670.8 / 546.2 | 669.5 / 544.0 | 588.6 / 571.5 | 569.3 / 552.5 | 561.0 / 538.6 |
| fop CI | 94.2 / 70.0 (3) | 90.8 / 68.0 (3) | 78.1 / 74.4 | 73.8 / 70.3 (3) | 74.0 / 65.7 (3) |
| fop 1obj | 318.7 / 267.9 (3) | 317.5 / 268.5 (3) | 285.4 / 281.5 | 277.1 / 273.6 (3) | 273.8 / 264.6 (3) |
| batik CI | 59.9 / 41.7 (3) | 59.2 / 42.0 (3) | 48.3 / 45.4 | 46.0 / 43.3 (3) | 45.6 / 40.0 (3) |
| batik 1obj | 112.3 / 83.4 (3) | 112.3 / 83.5 (3) | 93.7 / 90.5 | 89.1 / 86.1 (3) | 88.0 / 82.0 (3) |
| spring CI | 201.1 / 163.0 (3) | 197.1 / 160.9 (3) | 178.5 / 173.6 | 170.5 / 165.7 (3) | 163.8 / 152.7 (3) |
| spring 1obj | 410.1 / 332.9 | 401.9 / 328.4 | 354.9 / 349.9 | 341.6 / 336.7 | 332.9 / 321.7 |

antlr (DaCapo 2006), 3 runs each, compute: context-insensitive 39.0 (io1),
42.1 (io16 arrival), 37.8 (io16 sorted); 1-object-sensitive 67.1, 71.3, 64.6.

alfresco (webapps, context-insensitive, `--open-programs jackee`, with
`--choice-bound`: without it the analysis did not finish, over 50 min and
240 GB at `-j8`), 1 run each, cores 96-127:

| format | io-jobs 1: total / load / write / compute | io 8 arrival ids | io 16 arrival ids | io 8 sorted ids | io 16 sorted ids |
|---|---|---|---|---|---|
| CSV | 1049 / 78.7 / 13.3 / 957 | 1051 / 21.2 / 0 / 1030 | 1060 / 13.9 / 0 / 1046 | 911 / 53.2 / 0 / 858 | 893 / 29.8 / 0 / 864 |
| Parquet snappy | 990 / 70.0 / 15.2 / 904 | | | 908 / 49.6 / 0.1 / 858 | 890 / 28.8 / 0.2 / 861 |

Sorted interning collects 42.4M symbols in 23-42 s here (collect, sort,
insert) and repays it several times in evaluation. With `--choice-bound` the
outputs depend on symbol ids (which tuple a choice keeps), so they are not
expected to equal across io-jobs settings and were not used as a correctness
check (18 of 40 CSV outputs differed between io-jobs 1 and 8/16, arrival ids).
