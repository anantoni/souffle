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

### 5. Splitting loops (compiled programs)

On the big Doop cases (eclipse-1cs, spring-2objH, h2-1cs) only 9 to 13 of 16
cores were busy. A per-loop trace showed why: at the end of a rule loop one
partition chunk was still running while the other threads waited at the
region's barrier.

- `partition()` cuts the outer relation into about 400 chunks of equal tuple
  counts, and `omp for schedule(dynamic)` hands them out.
- The cost per outer tuple is very uneven. Outer tuples whose join keys have
  large inner ranges sit next to each other in index order, so a few chunks
  hold most of the work.
- On spring-2objH (16 threads, 230 s traced run), the rule loops lost 72 s
  against perfect balance. 63 s of that was one chunk running longer than the
  fair share of its loop. No single outer tuple was the problem (1.2 s).
- Most of it came from one rule version: `VarPointsTo` with delta
  `VarPointsTo` joined with `HeapInterproceduralAssign`, 79 s wall for
  17 s of work per thread.

Parallel scans now run as a `souffle::SplittingLoop`
(`souffle/utility/ParallelUtil.h`):

- Threads take whole chunks from a shared counter, as before.
- A chunk is processed in blocks of `SOUFFLE_PAR_SPLIT_BLOCK` outer tuples
  (default 2).
- After each block the thread checks whether threads are idle, meaning all
  chunks are taken. If fewer ranges are on offer than threads are idle, it
  hands the upper half of its remaining range to the pool.
- It does so only if that half holds at least 50 µs of work, estimated from
  the pace of the range so far. Below that, the hand-over costs more than it
  saves; without this check spring-ci was 4% slower.
- Idle threads take ranges from the pool and split them again in the same
  way. They spin briefly, then sleep on a condition variable that new offers
  and the last working thread signal.
- Every outer tuple is processed exactly once. A loop whose body contains a
  `Break` keeps the old chunk loop, because a break would then end a block
  instead of a chunk.

This is not Doop-specific: it reacts to time, not to keys or relations.

### 6. Concurrent flushes and merges (compiled programs)

Every iteration ends with one flush per buffered relation and one merge per new
relation. Each used to be its own parallel region with several barriers. In the
master-index phase of a partitioned insert only 10 to 12 of 16 threads were
busy (spring-2objH: 17.4 s wall for 204 core-s).

- The flushes before a loop exit form one `souffle::bulk::Group`.
- In a run of merge, swap and clear statements, a merge moves into the group
  if it conflicts neither with the statements before it in the run nor with
  the merges already in the group. Conflicts are judged by the RAM relations
  each statement reads and writes. The other statements keep their order after
  the group.
- `Group::run()` starts one parallel region with one task per operation. Each
  phase of a partitioned insert is a task loop, so a thread that finishes its
  part of one relation's phase works on another relation.

Eclipse-1cs at 32 threads: 168.8 and 171.7 s without, 163.1 and 164.6 s with.

### 7. Writing the outputs

On eclipse-1cs the end of the run waited about 23 s for the outputs. Almost
all of it was `VarPointsTo`: 403 million rows, about 187 GB of CSV. Its store
can only start when its stratum ends, near the end of the run. One ext4 file
takes about 7 to 8 GB/s however many threads write it, so the write itself is
the floor. Two costs came on top of it:

- The thread that copied tuples into blocks also wrote them, and while it
  waited for a block it helped format other blocks. A separate writer thread
  now only writes blocks in order. `VarPointsTo` took 30.0 s before and 25.5 s
  after (7.3 GB/s).
- Destroying the program object at exit freed every relation, which took 8 s
  on eclipse, 5 s on h2 and 3 s on spring. Standalone compiled programs now
  leave this to the operating system. They still destroy it when built with
  AddressSanitizer, profiling or provenance.

`SOUFFLE_IO_STATS=2` also lists the slowest stores, with the times each was
queued, started and finished.

### Interpreter coverage

The interpreter gets items 3 and 4, not items 5 to 7. It does not get the partitioned merge or the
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
| `--no-split-loops` (souffle, when compiling) | parallel scans hand out whole chunks only, as before |
| `--no-bulk-groups` (souffle, when compiling) | flushes and merges run one after another |
| `SOUFFLE_BULK_GROUP=0` (run time) | the same, at run time |
| `SOUFFLE_PAR_SPLIT_BLOCK=n` (run time) | outer tuples per block of a splitting loop (default 2); 0 turns splitting off |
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

### Splitting loops on the big Doop cases

Cores 48-63 (`numactl -m 0`) at 16 threads; cores 48-63 plus their SMT
siblings 176-191 at 32 threads, so 32 threads share 16 physical cores here.
`OMP_WAIT_POLICY=passive`, `--io-jobs=16`. Wall-clock seconds, median of 3.
"combined" is the branch before item 5. Every run's outputs have the same row
sets as combined.

| case | threads | combined | with item 5 | busy cores before -> after |
|---|---|---|---|---|
| spring 2-object-sensitive+heap | 16 | 215.7 | 154.2 | 9.9 -> 13.8 |
| eclipse 1-call-site-sensitive | 16 | 287.3 | 225.3 | 9.1 -> 12.0 |
| h2 1-call-site-sensitive | 16 | 174.1 | 146.6 | 10.6 -> 12.8 |
| spring 2-object-sensitive+heap | 32 | 184.6 | 117.9 | 15.1 -> 24.7 |
| eclipse 1-call-site-sensitive | 32 | 262.3 | 184.9 | 13.2 -> 20.1 |
| sunflow 1-object-sensitive | 16 | 15.1 | 14.5 | 9.3 -> 10.2 |
| spring context-insensitive | 16 | 16.5 | 16.5 | 10.0 -> 10.6 |

Peak memory does not change.

What is left on eclipse at 32 threads (traced run, 188 s): rule loops lose
20 s against perfect balance (107 s before), merges and flushes 13 s, and 43 s
are outside both, 24 s of it waiting for the output files to be written.

## Tests

- The full test suite passes in three runs:
  - default settings;
  - `SOUFFLE_IO_JOBS=8`;
  - forced: `SOUFFLE_BULK_MIN=0` (every merge or flush of two or more tuples is
    partitioned) and `SOUFFLE_PAR_MIN_TUPLES=4`.
- The unit test `test_bulk_insert` checks flushes and merges against `std::set`.
  It uses a relation with a full master index, a second full index and a partial
  multiset index, at sizes from 0 to 200,000, with duplicates and overlap.
- The unit test `test_split_loop` checks that a `SplittingLoop` passes every
  tuple exactly once, for chunk counts, block sizes and thread counts, and that
  a loop with its cost in one chunk gets split.
- The unit test `test_bulk_insert` also runs six flushes and six merges of
  different sizes in one `Group` and checks them against `std::set`.
