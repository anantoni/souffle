# Parallel rule evaluation on machines with many caches

This branch changes how compiled Soufflé programs (and partly the interpreter)
use their evaluation threads (`-j`). It targets CPUs with several last-level
caches, such as AMD EPYC, which has one L3 cache per CCD of 8 cores.

## Why

Measured on Doop (sunflow 1-object-sensitive, 16 threads, AMD EPYC 9555):

- Without the changes, the work in parallel loops took 3.6 times the CPU time
  of the same work at 1 thread.
- `perf c2c` showed about 60% of sampled L3 misses were HITM: the cache line was
  modified in another core's cache.
- The cause: all threads insert into the same B-trees (the `new` relations and,
  in merges, the full relations). Neighbouring keys come from different threads,
  so the same leaves are written from different caches.
- Threads that float over all cores of the process make this worse. 16 threads
  on 2 CCDs ran faster than 16 threads spread over 8 CCDs.

## What changes

### 1. Partitioned merge (compiled programs)

A query that copies a whole relation into another becomes
`souffle::bulk::merge(dst, src)` (`souffle/datastructure/BulkInsert.h`). These
queries are `FOR t IN src INSERT (t.0, .., t.n) INTO dst`, for example new into
full, or full into delta.

How the merge works:

- The tuples are split into key ranges of the master index, using splitters
  sampled in index order.
- One task per range sorts the range and inserts it with its own operation
  hints, so each B-tree leaf is written by one thread, in key order.
- Tuples that were new in the master index are then split and inserted the same
  way into each secondary index.

The result is the same as `insert()`: a tuple goes into the secondary indexes
only if it was new in the master index. This also holds for partial-order
(multiset) indexes.

Merges of fewer than `SOUFFLE_BULK_MIN` tuples (default 1024) run on the
calling thread, tuple by tuple.

### 2. Per-thread insert buffers (compiled programs)

The synthesiser looks at each loop. A relation is buffered when all of these
hold:

- it is a temporary relation (in practice `@new_X`);
- the statements before the loop's first exit only insert into it with a plain
  `INSERT`, and never read it;
- there is no nested loop, exit or call before that exit.

For each such relation:

- rules push tuples into a buffer of the running thread
  (`souffle::bulk::InsertBuffer`);
- right before the exit check, the buffer is flushed with the same partitioned
  insert (`souffle::bulk::flush`), so every later read sees all tuples.

Relations that do not qualify keep the old direct insert.

### Which relations take part in 1 and 2

- Included: direct B-tree relations without auxiliary columns.
- Excluded, with the old code used instead:
  - eqrel and brie relations;
  - indirect B-trees (arity above 6);
  - relations with deletion (`btree_delete`);
  - provenance and lattice relations.
- Both features are off when the program is compiled with profiling (`-p`) or
  provenance.

### 3. Compact thread placement (compiled programs and interpreter)

This applies when the process may run on more physical cores than it has
evaluation threads, for example `-j16` on a 64-core mask. The OpenMP workers
are then restricted to the fewest consecutive whole L3 groups that hold one core
per thread (`souffle/utility/ThreadPlacement.h`).

- The groups are read from `/sys/devices/system/cpu`, and only CPUs in the
  process mask (`taskset`, cgroups) are used.
- Threads still float inside those groups.
- Which block of groups is used depends on the process id. This spreads
  concurrent processes, such as a test suite, over the machine.
- IO threads (`--io-jobs`) keep the full process mask. Binding the IO threads
  too, as `OMP_PROC_BIND` does, made loading 15 s slower on sunflow.
- The placement runs in the main program of standalone compiled binaries and in
  the interpreter. Programs embedded through `SouffleProgram` are not changed.

### 4. Cheaper small parallel loops (compiled programs and interpreter)

- The parallel scan loop is the last statement of its parallel region, so its
  own barrier is dropped (`pfor_nowait`). The region's end barrier remains.
- A parallel loop forks threads only if it has at least
  `SOUFFLE_PAR_MIN_CHUNKS` chunks (default 0) and at least
  `SOUFFLE_PAR_MIN_TUPLES` outer tuples (default 1, so it forks whenever there
  is any work). Tuples are counted only up to the threshold.

### Interpreter coverage

The interpreter gets items 3 and 4. It does not get the partitioned merge or the
insert buffers, because it uses its own relation classes.

## Switches

| switch | effect |
|---|---|
| `--no-partitioned-merge` (souffle, when compiling) | merges tuple by tuple, as before |
| `--no-insert-buffers` (souffle, when compiling) | rules insert directly into the shared B-trees |
| `SOUFFLE_BULK_MIN=n` (run time) | smallest merge or flush that is partitioned (default 1024) |
| `SOUFFLE_THREAD_PLACEMENT=off` (run time) | no thread placement; also off when `OMP_PROC_BIND`, `OMP_PLACES` or `GOMP_CPU_AFFINITY` is set |
| `SOUFFLE_PAR_MIN_TUPLES=n` (run time) | fork a parallel loop only with at least n outer tuples (default 1) |
| `SOUFFLE_PAR_MIN_CHUNKS=n` (run time) | fork a parallel loop only with at least n chunks (default 0) |
| `GOMP_SPINCOUNT=10000` (run time, GCC OpenMP) | optional, not a default: threads spin briefly before sleeping, which speeds up the many short parallel regions at the cost of CPU time |

## Measurements

### Setup

- Machine: ursa, AMD EPYC 9555 (2 x 64 cores, 8-core CCDs, one L3 per CCD).
- Cores 64-127 only (one socket), `numactl -m 1`, `OMP_WAIT_POLICY=passive`.
- Compiled programs: `--io-jobs=16`, join plans (`.plan`), mimalloc.
- Each figure is the median of 3 runs, in wall-clock seconds.
- Configurations compared:
  - "before" is the same branch without these changes;
  - "new" is this branch with its defaults and no environment variables.
- Every run's 28 output relations have the same row sets as Soufflé 2.4.1.

### sunflow 1-object-sensitive

| threads | Soufflé 2.4.1 | before | new | FlowLog 0.8.0 |
|---|---|---|---|---|
| 1 | 87.4 | 63.2 | 62.0 | - |
| 4 | 54.4 | 36.0 | 22.7 | - |
| 16 | 41.9 | 22.7 | 14.5 | 19.0 |
| 32 | 41.5 | 22.2 | 15.1 | 17.4 |

### spring (context-insensitive)

| threads | Soufflé 2.4.1 | before | new | FlowLog 0.8.0 |
|---|---|---|---|---|
| 1 | 118.7 | 86.1 | 84.4 | - |
| 4 | 70.1 | 44.3 | 28.7 | - |
| 16 | 53.4 | 24.8 | 16.3 | 24.0 |
| 32 | 51.4 | 22.9 | 16.0 | 21.4 |

At 16 threads, CPU time falls from 260 to 142 cpu-s on sunflow, and from 293 to
171 cpu-s on spring. Peak memory is about the same as before.

### Effect of each change at 16 threads

Wall-clock seconds, median of 3.

| configuration | sunflow | spring |
|---|---|---|
| no new features, no placement (nowait only) | 21.1 | 23.1 |
| + thread placement | 17.3 | 19.2 |
| + partitioned merge | 16.3 | 18.2 |
| + insert buffers (= new) | 14.5 | 16.3 |
| new without placement | 16.0 | 17.9 |
| new + `GOMP_SPINCOUNT=10000` | 14.3 | 15.8 |
| new + `SOUFFLE_PAR_MIN_TUPLES=32` | 14.1 | 16.0 |

- With `GOMP_SPINCOUNT=10000` at 32 threads: sunflow 14.2 s, spring 14.8 s.
- The tuple gate at 32 gains 0.3 to 0.4 s. That is too little to justify the
  risk of running a loop over a few outer tuples with heavy inner joins on one
  thread, so the default stays 1.

### At 32 threads

New is about as fast as at 16 threads, or slightly slower on sunflow (15.1 s
against 14.5 s). Placement then uses 4 L3 groups instead of 2, so more of the
B-tree writes cross caches again. Within one socket, 16 threads is the better
setting for these programs.

### A third program: batik 1-object-sensitive

16 threads, 3 runs each; 28 output relations, all row-set equal to Soufflé 2.4.1.

| configuration | wall (s) |
|---|---|
| Soufflé 2.4.1 | 103.3 |
| this branch, `--no-insert-buffers --no-partitioned-merge`, `SOUFFLE_THREAD_PLACEMENT=off` | 52.8 |
| new (defaults) | 40.7 |

## Tests

- The full test suite passes in three runs:
  - default settings;
  - `SOUFFLE_IO_JOBS=8`;
  - forced: `SOUFFLE_BULK_MIN=0` (every merge or flush of two or more tuples is
    partitioned) and `SOUFFLE_PAR_MIN_TUPLES=4`.
- The unit test `test_bulk_insert` checks flushes and merges against `std::set`.
  It uses a relation with a full master index, a second full index and a partial
  multiset index, at sizes from 0 to 200,000, with duplicates and overlap.
