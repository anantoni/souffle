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

### 8. Concurrent rules (compiled programs)

Each rule evaluation was its own parallel region, with a barrier at its end.
An iteration of the Doop loops forked a median of 90 to 180 regions
(counted at 16 threads, see below), and each one waited for its slowest thread.
Most of those rules do not depend on each other within the iteration.

What the compiler checks:

- It looks at runs of rules (RAM queries) in a sequence. Nested sequences that
  hold only rules are spliced in.
- It reads the RAM relations each rule reads and inserts into.
- A rule joins the current group unless it reads a relation that a rule of the
  group writes, or writes one that a rule of the group reads. Two rules that
  insert into the same relation do not conflict.
- A conflict closes the group and starts the next one, so conflicting rules
  keep their order.
- In a semi-naive loop the rules of one iteration read full and delta
  relations and insert into new relations, which no rule of that iteration
  reads. On the Doop programs the compiler found no conflict at all: the main
  loop of spring-ci becomes one group of 374 rules.

Which rules take part:

- Rules whose outer operation is a splittable parallel scan or index scan run
  as loops of the group.
- Rules without a parallel operation (for example nullary heads) run as a
  task on one thread. If such a rule inserts through a query buffer (a single
  scan outside of loops, flushed in bulk), the group declares the buffer and
  flushes it after its parallel region. A flush inside the region ran while
  other rules of the group inserted into the same relation: the bulk build of
  the still empty index lost their tuples or aborted (`BTree.h bulkLoad:
  Assertion empty()`). `bulk::flush` and `bulk::merge` now abort with a
  message unless they run outside of any parallel region (a cold out-of-line
  check: an inline `assert` there cost cspa-httpd 7% through code layout).
  Test: evaluation/concurrent_query_buffer.
- Batch-skip queries (docs/batch-skip.md) take part since item 9.
- These keep their own parallel region: other parallel operations
  (aggregates, existence checks) and scans with a `break`. Later rules that
  conflict with none of them may move ahead of them into the group.
- Rules with erase (subsumption), guarded inserts (choice, lattices) or
  auto-increment end the run, as do merges, swaps, clears, IO, exits, calls
  and loops.
- Everything is off with profiling and provenance.

How a group runs (`souffle::RuleGroup`, `souffle/utility/ParallelUtil.h`):

- The calling thread first computes each rule's partition. A rule whose outer
  conditions fail gets an empty one.
- One parallel region follows, with the program's one team of threads.
- Every thread takes chunks of the first rule's `SplittingLoop`, moves on to
  the next rule as soon as no chunk of it is left, and so on. There is no
  barrier between rules.
- The loops of a group share one set of counters (idle threads, threads at
  work, ranges on offer). A thread that is through all rules is idle: it helps
  with ranges that working threads split off, in any rule, and leaves when no
  thread works and nothing is offered.
- Rule bodies contain no parallel constructs (query buffer flushes come after
  the region), so there is no nested
  parallelism and no oversubscription. One shared pool was chosen over OpenMP
  tasks because a task cannot hand half of its range to idle threads while it
  runs, which is what keeps the skewed rules of item 5 balanced.

`SOUFFLE_SCHED_REPORT=1` set while compiling prints how many rules were
grouped, and why the other statements kept their barrier.

### 9. Batch-skip queries in the rule groups (compiled programs)

After item 8, a profile of the regions that still fork showed batch-skip
queries as the largest kind. Region calls and wall time inside them come from
a preload library on `GOMP_parallel`, one run at 16 threads; each outlined
function was mapped to its line of the generated code. The wall time includes
the rule work done inside the regions.

| kind | spring 2objH: regions per iteration | share of run wall | eclipse 1cs: regions per iteration | share of run wall |
|---|---|---|---|---|
| batch-skip, plain form | 12.2 | 48.5% | 10.5 | 25.6% |
| batch-skip, skipping form | 12.3 | 11.4% | 7.4 | 6.9% |
| flushes and merges (bulk groups) | 7.9 | 13.7% | 6.4 | 19.8% |
| rule groups (item 8) | 1.0 | 9.0% | 0.9 | 16.8% |
| set-layout merges (`SetLayout.h`) | 5.7 | 2.6% | 4.1 | 5.8% |
| other regions in the generated code | 0.3 | 1.6% | 0.2 | 1.4% |
| scans with a break | 0.0 | 0.0% | 0.0 | 0.0% |

How batch-skip queries join:

- A batch-skip query whose plain form is a splittable parallel scan becomes a
  loop of the group. Whether it skips is decided before the group runs:
  `useSkip` reads only the rule's state from earlier queries. `endQuery` runs
  after the group, once per query, in program order.
- Plain form: the ordinary loop body.
- Skipping form of an edge-delta query whose outer loop is that scan: the same
  claim-and-skip body per outer tuple, inside the group's region. A thread
  keeps a `batchskip::Local` per visit to the loop and merges it into the rule
  at the end of the visit.
- Skipping form of a payload-delta query: it scatters, sorts and groups the
  delta in phases with barriers of their own, so it runs alone, in its own
  region, before the group starts. It conflicts with no rule of the group.
- On spring 2objH, 72 of the 74 batch-skip queries join; 35 of them can skip
  inside the group.

Measured like item 8 (cores 32-47, plus SMT siblings 160-175 at 32 threads;
median of 3, the two builds alternating; outputs hash-equal to stack in every
run). "compute" is wall time minus the final wait for the output files, which
varied by up to 20 s between runs because of other disk traffic.

| case | threads | item 8 wall | item 9 wall | item 8 compute | item 9 compute | regions per iteration (median) |
|---|---|---|---|---|---|---|
| spring 2-object-sensitive+heap | 16 | 120.2 | 117.4 | 113.8 | 111.2 | 45 -> 24 |
| spring 2-object-sensitive+heap | 32 | 91.1 | 89.1 | 85.1 | 82.6 | |
| eclipse 1-call-site-sensitive | 16 | 182.0 | 178.6 | 156.1 | 152.7 | 24 -> 11 |
| eclipse 1-call-site-sensitive | 32 | 155.1 | 143.2 | 121.5 | 116.3 | |
| h2 1-call-site-sensitive | 16 | 104.2 | 102.2 | 96.8 | 95.3 | 35 -> 15 |
| h2 1-call-site-sensitive | 32 | 85.5 | 84.5 | 78.3 | 76.9 | |
| spring context-insensitive | 16 | 14.4 | 14.5 | 13.5 | 13.7 | 37 -> 14 |
| sunflow 1-object-sensitive | 16 | 11.6 | 11.3 | 11.0 | 10.7 | 37 -> 14 |

The gain is 1 to 4% of compute time on seven of the eight; spring-ci does not
change. Peak memory does not change. After item 9 the largest kinds of region
left are the flushes and merges (bulk groups, 6 to 8 per iteration), the
skipping forms of payload-delta queries (4 to 7) and the set-layout merges (4
to 6).

### 10. End-of-iteration merges, clears and inserts into empty indexes (compiled programs)

A profile of the combo3 build (16 threads) put 77 s of h2 2-type-sensitive+heap
into merges, 48 s into flushes and 27 s into swaps and clears; eclipse
1-call-site-sensitive: 26, 18 and 7 s. Only 10 to 12 of 16 cores were busy in
merges and about 7 in clears.

What changes:

- **One group for the merges of an iteration.** The translator puts the merge,
  swap and clear of each relation in a sequence of its own, so each merge run of
  item 6 held one merge and the merges ran one after another. A sequence that
  holds only merges (bulk or set-layout), swaps and clears is now spliced into
  its parent, so all bulk merges of an iteration (and of a stratum's start and
  end) form one `bulk::Group`. Set-layout merges (`mergeFrom`) stay in the run,
  in place. Switch: `SOUFFLE_MERGE_GROUP=0`.
- **Concurrent clears.** In such a run, a clear of a direct B-tree relation
  that no later statement of the run touches moves to the end; these clears run
  as concurrent tasks (`bulk::ClearGroup`). Inside a parallel region
  `btree::clear` frees the subtrees of the top two levels by tasks. Clears of
  other relations stay in place: with set-layout relations in the clear groups
  (which give their memory back to the system), h22typeH spent 100 s more
  system time and the clear groups took 12.2 s instead of 6.9 s on one thread.
  Switch: `SOUFFLE_CLEAR_GROUP=0`.
- **Parallel free of big trees.** The generated `purge()` of a direct B-tree
  relation calls `btree::clearParallel()`: a tree of four or more levels that is
  cleared outside a parallel region is freed by the tasks of a region of its
  own (for example the end-of-stratum frees of big intermediate relations).
  Switch: `SOUFFLE_PAR_CLEAR=0`.
- **Bulk load into an empty index.** A flush into a new relation, or a merge
  into an empty relation, inserts into an empty master index. Then each key
  range is sorted and freed of repeats, and the B-tree is built bottom up from
  the ranges (`btree::bulkLoad`): leaves filled by tasks, inner levels on one
  thread. No locks and no node splits. Switch: `SOUFFLE_BULK_LOAD=0`.
- **Radix sort.** Generated comparators of up to four integer columns get
  `sort_key(t)`, an unsigned key in the comparator's order (signed columns have
  their sign bit flipped). The range sorts of flushes and merges use an LSD radix
  sort on it (8-bit digits; a digit that is equal in all keys is skipped).
  Switch: `SOUFFLE_BULK_RADIX=0`.
- **Two key ranges per thread** in every partitioned insert, so a thread that
  finishes its range early takes another one. Switch: `SOUFFLE_BULK_SPLIT=k`.
- `SOUFFLE_BULK_TIMES=1` prints the wall time of flushes, merges and clear
  groups at exit (outermost calls only).

Not done: a lock-free merge into the full relation. The full relation is not
empty, so neighbouring ranges share leaves and inner nodes at their edges; and
the lock cost the profile showed is mostly the first touch of a leaf that is not
in cache, which a lock-free insert would pay too. Node pools kept across
iterations were not needed after the concurrent clears and the bulk load.

Effect of each part on eclipse 1-call-site-sensitive (16 threads, one run each,
phase times from `SOUFFLE_BULK_TIMES`; the clear column counts clear groups
only):

| configuration | compute s | flush s | merge s | clear s |
|---|---|---|---|---|
| all switches of item 10 off | 157.2 | 17.9 | 26.0 | 7.0 |
| merge groups, clear groups, bulk load (no radix sort, 1 range per thread) | 140.4 | 15.0 | 22.1 | 1.9 |
| the same without bulk load | 147.9 | 18.4 | 22.7 | 1.6 |
| the same without merge groups | 146.5 | 15.4 | 26.7 | 1.5 |
| plus radix sort | 133.1, 136.8 | 10.1, 11.0 | 20.1, 21.3 | 1.8, 1.9 |
| plus 2 ranges per thread (the defaults) | 131.9 | 9.5 | 18.5 | 1.8 |
| plus 4 ranges per thread | 153.5 (other load on the machine) | 10.4 | 18.2 | 1.9 |

Clear groups on and off (`SOUFFLE_CLEAR_GROUP=0`) after the restriction to
B-tree relations, compute seconds: eclipse 1cs 130.7 and 129.8 on, 133.2 and
132.9 off; h22typeH (set-layout plans) 429.5 and 430.9 on, 439.1 and 439.7 off;
h2 2typeH (one run each) 447.0 on, 460.8 off (clear groups 6.3 against 14.6 s).

Against combo3 (cores 64-79, `numactl -m 1`, 16 threads, the builds
alternating; median of 3 runs, of 2 for the two h2 2-type-sensitive+heap cases;
every run of this branch hash-equal to the reference outputs; "compute" is wall
time minus the final wait for the output files, which varied with other disk
traffic on the machine):

| case | combo3 compute | item 10 compute | combo3 wall | item 10 wall | user CPU | peak RSS GB |
|---|---|---|---|---|---|---|
| h2 2-type-sensitive+heap | 524.1 | 452.1 (-13.7%) | 592.6 | 542.9 (-8.4%) | 7031 -> 6476 | 296.5 -> 296.1 |
| h2 1-call-site-sensitive | 87.9 | 75.3 (-14.3%) | 94.2 | 85.1 (-9.7%) | 1152 -> 1070 | 46.8 -> 46.6 |
| eclipse 1-call-site-sensitive | 156.2 | 131.3 (-15.9%) | 181.4 | 162.4 (-10.5%) | 2098 -> 1903 | 86.0 -> 85.7 |
| spring 2-object-sensitive+heap | 65.0 | 58.0 (-10.7%) | 70.4 | 65.1 (-7.5%) | 844 -> 791 | 27.9 -> 27.0 |
| h2 2-type-sensitive+heap, set-layout plans | 486.9 | 430.2 (-11.6%) | 552.8 | 518.8 (-6.2%) | 6367 -> 5901 | 138.8 -> 140.1 |

The four plain-plan rows were measured before the last change (set-layout
merges in the run, clear groups for B-tree relations only), which does not
change their generated code except for clears of non-B-tree relations; eclipse
with the final build: 130.7 and 129.8 s compute. The set-layout row is the final
build.

Phase times with the defaults (merge / flush / clear groups, s): h2 2typeH
52.7 / 28.1 / 6.2 (profile of combo3: 77.4 / 47.8 / 26.6 swap and clear);
eclipse 18.4 / 9.4 / 1.7 (26.0 / 17.9 / 6.8); h22typeH 25.2 / 28.2 / 5.2
(bulk merges only; flush 48.0 in the profile).

### 11. Writing big outputs while the fixpoint runs (compiled programs)

Item 7 left the end of the run waiting for `VarPointsTo`: 26 s of 190 s on
eclipse-1cs (201.6 GB); on h2-2typeH (457 GB) 63 s of 650 s on a quiet disk
and up to 154 s when another job writes to the same disk.
`SOUFFLE_IO_STATS=2` now also prints, for every write of a million rows or
more, where its time went (`io-stats: write NAME rows= bytes= total=
produce= (blocked) format-cpu= writer: write= wait-format= wait-queue=`).
On eclipse the writer thread spends 30.6 of 30.6 s in `write()` (6.6 GB/s)
and never waits for formatting (112 cpu-s, spread over the IO threads). So the
time is the file write, not formatting or copying.

The write cannot get much faster on these runs:

- One ext4 file takes one `write()` at a time. On ursa's home file system
  (one NVMe): one thread writes 6.8 GB/s into the page cache, 8 threads into
  one file 5.2 GB/s, 8 threads into 8 files 35 GB/s; `O_DIRECT` 5.7 GB/s from
  1 to 16 threads (the device); `dd conv=fdatasync` 2.5 GB/s. Filling a
  preallocated file through a shared mapping reaches 10 GB/s from 8 threads.
- The runs are in a cgroup with `MemoryMax=400G`. Its dirty-page limit holds
  about 40 to 60 GB of dirty data, so after the first ~50 GB a big output goes
  at the speed of write-back (about 5 GB/s). On h2 the cgroup is also full
  (160 GB of heap and 242 GB of page cache) 37 s into the write.

A version that copied blocks into the file through a mapping from many
threads (tried and removed) gave nothing for this reason (eclipse 191.0 s
against 191.5 s) and doubled the system time.

What helps is to write while the fixpoint runs. The synthesiser looks for a
store of a relation R where

- R is computed by a loop in which the only change to R is the merge of
  `@new_R` into R, followed, with no exit in between, by the swap of
  `@delta_R` and `@new_R`;
- between the loop and the store there are only clears of other relations
  and other stores;
- R has a record or ADT column.

It then emits `asyncIO.streamBegin()` and `streamAppend(R)` before the loop,
`streamAppend(@delta_R)` after the swap (the round's new tuples) and
`streamFinish()` at the store, which writes what is left on the IO pool. At
run time (on by default, `SOUFFLE_STREAM_OUTPUT=0` turns it off; with `--io-jobs` > 1,
more than one evaluation thread, `IO=file` without compression or `IO=parquet`) each append copies the tuples at once,
in parallel over the relation's partition (0.75 s in total for the 403M rows of
eclipse); a writer thread per stream keeps at most 4 blocks formatting on the
IO pool (`SOUFFLE_STREAM_WINDOW`) and writes them in order. Every 1 GiB the pages more than
48 GiB behind the end of the file are dropped from the page cache, so the
output does not fill the memory the evaluation needs
(`SOUFFLE_STREAM_CACHE=lag`; `sync` writes back and drops every GiB, `keep`
leaves it to the kernel).

The file holds the same rows. Their order is the order in which they were
found, not index order. This is only done where the order of the rows already
depends on thread timing: a record or ADT column (record ids are handed out
by the evaluation threads as they create records) and more than one
evaluation thread. Two runs of the unchanged branch already write
`VarPointsTo`, `CallGraphEdge`, `ReachableContext` and six more eclipse
outputs in different orders.

The CSV writer now formats blocks without iostreams (`SOUFFLE_IO_FAST_FORMAT=0`
turns this off): the column
types (integer, unsigned, symbol, records, also recursive) are resolved once.
The text is the same. Floats, ADTs and `rfc4180` keep the old path. It halves
the formatting CPU (`VarPointsTo` on eclipse: 112 to 61 cpu-s), which matters
once formatting runs next to the evaluation.

The cost: formatting next to the evaluation slows the fixpoint by 4 to 8%
(compute on eclipse 165.8 to 176.2 s, h2 587.8 to 618.2 s). On eclipse,
streaming that only copies the tuples costs nothing (compute 163.2 s),
formatting without writing costs about 7 s, formatting and writing 9 to 11 s.
Running the IO threads at nice 19 (`SOUFFLE_IO_NICE=19`; default 0), the window
of 4 and the page-cache mode each change the wall time by less than the
run-to-run spread (2 s). The final wait it removes is larger
on the big cases (27 s on eclipse, 100 to 150 s on h2) and about as large on
the small ones (spring, h2-1cs: 6 to 9 s), so it gains 10% on h2 and eclipse
and 1 to 3% on spring and h2-1cs (measurements below).

### Interpreter coverage

The interpreter gets items 3 and 4, not items 5 to 11. It does not get the partitioned merge or the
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
| `--no-concurrent-rules` (souffle, when compiling) | every rule runs in its own parallel region, as before |
| `SOUFFLE_CONCURRENT_RULES=0` (run time) | the same, at run time |
| `--no-batch-skip-groups` (souffle, when compiling) | batch-skip queries keep their own parallel region, as before item 9 |
| `SOUFFLE_SCHED_REPORT=1` (souffle, when compiling) | print what was grouped and why the other statements kept their barrier |
| `SOUFFLE_MERGE_GROUP=0` (run time) | the merges of a merge run go one after another (item 10) |
| `SOUFFLE_CLEAR_GROUP=0` (run time) | the clears of a merge run go one after another, each on one thread |
| `SOUFFLE_PAR_CLEAR=0` (run time) | a big B-tree cleared outside a parallel region is freed on one thread |
| `SOUFFLE_BULK_LOAD=0` (run time) | inserts into an empty master index go tuple by tuple, as before item 10 |
| `SOUFFLE_BULK_LOAD_FILL=p` (run time) | a bulk load done by a merge fills nodes to p percent (default 100) |
| `SOUFFLE_BULK_RADIX=0` (run time) | range sorts use `std::sort` instead of the radix sort |
| `SOUFFLE_BULK_SPLIT=k` (run time) | key ranges per thread in a partitioned insert (default 2, before item 10: 1) |
| `SOUFFLE_BULK_TIMES=1` (run time) | print the wall time of flushes, merges and clear groups at exit |
| `GOMP_SPINCOUNT=10000` (run time, GCC OpenMP) | optional, not a default: threads spin briefly before sleeping, which speeds up the many short parallel regions at the cost of CPU time |
| `SOUFFLE_STREAM_OUTPUT=0` (run time) | do not write outputs while their fixpoint loop runs (item 11, on by default) |
| `--no-stream-outputs` (souffle, when compiling) | no streaming code |
| `SOUFFLE_IO_FAST_FORMAT=0` (run time) | CSV blocks formatted with iostreams, as before (item 11) |
| `SOUFFLE_IO_NICE=n` (run time) | nice value of the IO threads (default 0) |
| `SOUFFLE_STREAM_WINDOW=n` (run time) | blocks of a stream formatted at once while evaluation runs (default 4) |
| `SOUFFLE_STREAM_CACHE=lag\|sync\|keep` (run time) | how the page cache of a streamed file is kept small (default lag) |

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

### Concurrent rules on the big Doop cases

Cores 32-47 (`numactl -m 0`) at 16 threads; cores 32-47 plus their SMT
siblings 160-175 at 32 threads. `OMP_WAIT_POLICY=passive`, `--io-jobs=16`.
"stack" is the branch before item 8. Wall-clock seconds, median of 3, runs of
the two builds alternating. Every run's outputs have the same row sets as
stack. Other jobs ran on other cores of the machine, so single runs vary by up
to 17%; in all 24 pairs of runs the new build was faster.

| case | threads | stack | with item 8 | busy cores | peak RSS (GB) |
|---|---|---|---|---|---|
| spring 2-object-sensitive+heap | 16 | 122.7 | 120.5 | 13.1 -> 13.4 | 16.3 -> 15.8 |
| spring 2-object-sensitive+heap | 32 | 95.6 | 92.0 | 23.6 -> 23.9 | 16.0 -> 16.2 |
| eclipse 1-call-site-sensitive | 16 | 191.0 | 181.4 | 11.3 -> 11.6 | 43.9 -> 43.5 |
| eclipse 1-call-site-sensitive | 32 | 161.4 | 154.6 | 18.6 -> 19.4 | 43.8 -> 44.1 |
| h2 1-call-site-sensitive | 16 | 111.1 | 104.3 | 11.9 -> 12.3 | 32.2 -> 32.3 |
| h2 1-call-site-sensitive | 32 | 94.8 | 88.3 | 20.2 -> 20.9 | 31.7 -> 31.7 |
| spring context-insensitive | 16 | 15.3 | 14.4 | 10.7 -> 10.9 | 5.3 -> 5.3 |
| sunflow 1-object-sensitive | 16 | 12.6 | 11.8 | 10.2 -> 10.1 | 4.3 -> 4.3 |

Parallel regions that fork, per fixpoint iteration (median over all
iterations of all loops, one run at 16 threads, counted by a preload library
on `GOMP_parallel`):

| case | iterations | stack | with item 8 | all regions of the run |
|---|---|---|---|---|
| spring 2-object-sensitive+heap | 523 | 176 | 45 | 79,924 -> 20,593 |
| eclipse 1-call-site-sensitive | 762 | 92 | 24 | 86,777 -> 22,378 |
| h2 1-call-site-sensitive | 662 | 145 | 35 | 80,548 -> 20,487 |
| spring context-insensitive | 464 | 158 | 37 | 63,317 -> 15,005 |
| sunflow 1-object-sensitive | 535 | 141 | 37 | 64,077 -> 16,922 |

The gain is 2 to 7%. The busy-core count rises little; CPU time falls too
(eclipse at 16 threads, median: 2,121 to 2,075 user seconds), so part of the gain is
less time spent forking, joining and waiting. The regions left are the batch-skip
queries (74 of them in the main loop keep their own region), other parallel
operations, the flushes and the merges; how they split was not measured.

### Writing outputs while the fixpoint runs (item 11)

Cores 48-63 (`numactl -m 0`), 16 threads, `--io-jobs=16`, sl5 plans,
`SOUFFLE_BATCH_SKIP_EXIT_HIT=0`, `OMP_WAIT_POLICY=passive`, each run in a
systemd scope with `MemoryMax=400G`, stack and out alternated. stack = branch
`stack` (344684e94); out = this branch with the fast formatter and streaming
(measured with them as flags, `SOUFFLE_IO_FAST_FORMAT=1 SOUFFLE_STREAM_OUTPUT=1`,
and IO threads at nice 19; now the defaults, nice 0); flags off = both off, one run. Compute = wall
minus the final wait; with streaming it includes the writing done meanwhile.
Medians; all runs in parentheses. Another job ran h2-2typeH on cores 64-79
during the h2 runs, so the final wait of stack on h2 (102 to 154 s) is higher
than on a quiet disk (63 s).

| case | build | wall (s) | compute | final wait | user CPU | peak RSS (GB) |
|---|---|---|---|---|---|---|
| h2-2typeH | stack | 693.8 (691.3, 696.3) | 587.8 | 105.6 | 7661 | 156.8 |
| h2-2typeH | out | 618.8 (623.0, 614.5) | 618.2 | 0.0 | 7505 | 156.4 |
| h2-2typeH | out, flags off | 740.2 | 585.9 | 153.9 | 7652 | 155.8 |
| eclipse-1cs | stack | 195.3 (195.5, 192.6, 195.3) | 165.8 | 26.8 | 2107 | 45.4 |
| eclipse-1cs | out | 176.7 (177.7, 176.7, 176.1) | 176.2 | 0.0 | 2101 | 44.7 |
| eclipse-1cs | out, flags off | 191.7 | 164.2 | 27.1 | 2095 | 45.3 |
| spring-2objH | stack | 77.7 (78.8, 77.7, 77.5) | 70.8 | 6.6 | 872 | 15.5 |
| spring-2objH | out | 76.7 (76.6, 77.1, 76.7) | 76.1 | 0.0 | 869 | 15.2 |
| h2-1cs | stack | 110.6 (113.8, 110.6, 110.1) | 102.8 | 7.6 | 1276 | 32.5 |
| h2-1cs | out | 107.6 (107.4, 107.6, 107.7) | 107.1 | 0.0 | 1262 | 33.2 |

Every run's 28 outputs have the row sets of the reference. Files whose order
is the same in all stack runs (19 to 21 of 28 per case) are byte-identical in
every out run; the streamed files (`VarPointsTo`, `CallGraphEdge`,
`ReachableContext`, and on the 2-object and 2-type cases also
`InstanceFieldPointsTo` and `StaticFieldPointsTo`) are among those whose order
already differs between stack runs.

## Tests

- With item 8, the full test suite (3,882 tests) passes with default settings
  and with `SOUFFLE_IO_JOBS=8`.
- Before item 8, the full test suite passed in three runs:
  - default settings;
  - `SOUFFLE_IO_JOBS=8`;
  - forced: `SOUFFLE_BULK_MIN=0` (every merge or flush of two or more tuples is
    partitioned) and `SOUFFLE_PAR_MIN_TUPLES=4`.
- The unit test `test_bulk_insert` checks flushes and merges against `std::set`.
  It uses a relation with a full master index, a second full index and a partial
  multiset index, at sizes from 0 to 200,000, with duplicates and overlap.
- Item 10: `test_bulk_insert` also checks `btree::bulkLoad` (sizes 1 to 199 and up
  to 300,000; full and 60% fill; inside and outside a parallel region; with
  `btree::check()` and with concurrent inserts afterwards), flushes and merges into
  empty relations (plain and grouped), concurrent clears in a `ClearGroup`,
  `clearParallel`, and the radix sort against `std::sort` (signed values, full and
  partial orders).
- The unit test `test_split_loop` checks that a `SplittingLoop` passes every
  tuple exactly once, for chunk counts, block sizes and thread counts, and that
  a loop with its cost in one chunk gets split.
- `tests/parallel_io` case `output_flags` (interpreted and compiled) compares the
  outputs with the defaults (fast formatter, streaming) and with either or both
  off against the sequential writer: byte for byte for relations of numbers and floats, as
  row sets otherwise, with a streamed relation of record columns and a header,
  a recursive record type, floats and `rfc4180`.
- The unit test `test_bulk_insert` also runs six flushes and six merges of
  different sizes in one `Group` and checks them against `std::set`.
- The unit test `test_rule_group` runs three splitting loops and two serial
  tasks in one `RuleGroup`, for sizes, chunk counts, block sizes and thread
  counts, and checks that every tuple is passed once and every serial task runs
  once. It also checks that a loop whose cost sits at its end gets split and
  helped, and that each task can run on its own.
- The evaluation test `batchskip_groups` (8 threads) runs edge-delta and
  payload-delta batch-skip queries, with set-layout and B-tree payloads, in
  rule groups. Its outputs must equal the interpreter's. With item 9 the full
  suite (3,890 tests) passes with default settings and with
  `SOUFFLE_IO_JOBS=8`.
- The evaluation test `concurrent_rules` (8 threads) has a recursive stratum
  of six relations with full scans, an index scan with a constant, a nullary
  rule, a scan with a break and several rules per relation, and a
  non-recursive stratum with several rules for one relation. Its outputs must
  equal the interpreter's.
