# Set layout: relations as keys -> shared sets

Status: prototype on branch `set-layout` (base `combined`, bff076a41).
Compiled programs only; the interpreter accepts the qualifier and keeps B-trees.

## Idea

A relation `R(k1..kn, p1..pm)` is stored as a map from key tuples to sets of
payload tuples:

- **Elements.** Every distinct payload tuple `(p1..pm)` gets a dense 32-bit
  element id.
- **Keys.** Every distinct key tuple gets a dense slot. A slot holds either a
  young set (still changing) or the id of an old, frozen set.
- **Sets.** Frozen sets live in a pool and are deduplicated by content
  (hash-consing). Many keys can share one frozen set.
- **Reverse index.** Element -> frozen sets that contain it -> keys that hold
  each set, and element -> young keys that contain it. It answers searches that
  bind payload columns without binding the whole key.
- **Generations.** At the end of each round (see below) keys that did not change
  for `age` rounds are frozen and their sets interned. A frozen key that gains
  an element is copied back to young storage ("demotion").

Example, Doop `VarPointsTo(hctx, value, ctx, var)`: key `(ctx, var)`, element
`(hctx, value)`. On sunflow 1-object-sensitive the final relation has 15.3M
tuples but 660,401 keys and 12,548 distinct sets (offline count, about 778k set
entries).

## Declaring a set-layout relation

```
.decl VarPointsTo(?hctx:HContext, ?value:Value, ?ctx:Context, ?var:Var) setlayout(?ctx, ?var)
```

- `setlayout(...)` is a representation qualifier like `brie`, `btree` and
  `eqrel`, and excludes them. It lists the key attributes by name, in key order.
  The other attributes, in declaration order, are the payload.
- The keys need not be a prefix of the attributes (`VarPointsTo` keys are the
  last two columns).
- Errors: unknown or repeated key names; no key, or no payload attribute;
  lattice attributes. Subsumption already requires `btree_delete`.
- Where the layout cannot apply, the relation silently uses the default
  B-tree: provenance mode, and relations derived by transformations (magic
  sets, existential reduction) whose attributes differ from the declaration.
- The `@new` and `@delta` relations of a recursive set-layout relation are
  plain B-trees.

### Automatic choice (`--auto-setlayout`)

`--auto-setlayout` (or `.pragma "auto-setlayout" ""`; on by default since release23,
`--no-auto-setlayout` turns it off, docs/defaults.md) marks relations itself;
relations with an explicit representation are left alone. It runs after the
AST transformations (ast/transform/AutoSetLayout.cpp).

1. **From the rule text.** Candidates are the relations of recursive SCCs with
   the default representation, arity 2 or more, no lattice attributes, no
   choice domain, not input. Each recursive rule of a candidate that copies some
   head columns unchanged from payload columns of one recursive body atom (the
   atom that supplies the most of them) is a *propagation* rule and proposes
   those columns; a rule with no such atom creates new elements (a *seed*, for
   example an allocation site) and does not vote. A relation takes the proposal
   most of its propagation rules make, against the current payloads of its SCC,
   until nothing changes (at most 16 passes). Ties go to the lower columns, a
   deterministic convention. The other columns are keys. Every choice is exact;
   it only changes speed and memory.
2. **Confirmed by data.** A run with `SOUFFLE_SETLAYOUT_VERDICT=FILE` appends
   one line per set-layout relation after merge `SOUFFLE_SETLAYOUT_SAMPLE_ROUND`
   (default 32) and a final one at exit (or when the relation is cleared):
   tuples, keys, distinct sets (by fingerprint) and
   ratio = tuples / (keys + entries of the distinct sets). The verdict is
   `confirm` when the ratio is at least `SOUFFLE_SETLAYOUT_MIN_RATIO` (default 2),
   else `reject`. `--auto-setlayout-verdicts=FILE` then skips the relations whose
   last verdict is `reject`.

Steps 1 and 2 are the static choice, kept as `--auto-setlayout-static`. By
default `--auto-setlayout` now uses the adaptive choice below. Step 1 still
picks the candidates and their keys, but the engine decides at run time which
of them become set layout.

### Adaptive choice (the default of `--auto-setlayout`)

Set layout costs a fixed amount per round (merge into the young sets, reverse
index, generational pass). It saves the B-tree's extra index orders and their
memory, and that saving grows with the relation. On Doop kafka (1-call-site,
about 1000 rounds) making all 57 candidates set layout cost 72 s more than plain
B-trees. Making only `InstanceFieldPointsTo` (1.8 billion tuples, two index
orders) set layout cost 3 s and saved 50 GB. In the rule text,
`InstanceFieldPointsTo` and `VarPointsTo` look alike (both have two index
orders, both copy their payload through). Only their size tells them apart:
`VarPointsTo` stays at 366 million tuples. So the choice is made in two steps:

1. **At compile time: could set layout remove an index order?** A candidate
   (step 1 above) becomes *switchable* if its B-tree needs at least two index
   orders (`SOUFFLE_SETLAYOUT_ADAPTIVE_MIN_ORDERS`, default 2) and every search
   binds columns by equality only, which is what set layout answers. All other
   candidates stay plain B-trees: with one order, set layout saves no index and
   only adds its per-round cost. `SOUFFLE_SETLAYOUT_ADAPTIVE_LOG=1` at compile
   time prints the decision for each candidate.
2. **At run time: is the B-tree big enough?** A switchable relation starts as a
   B-tree, with a type that also holds an (empty) set layout
   (souffle/datastructure/Hybrid.h). At every merge of `@new` into it the run
   checks (tuples after the merge) x arity x 4 bytes x (index orders) against
   `SOUFFLE_SETLAYOUT_SWITCH_GB` (default 32; `off` never switches). When the
   check passes, the relation switches once, for good. The set layout is filled
   in one round from the B-tree and the `@new` of that merge, the B-trees are
   freed (the secondary orders before the fill), and from then on every read,
   insert and merge goes to the set layout. Purging the relation returns it to
   B-tree mode.

The switchable type answers every operation in both modes. Its iterators and
ranges hold either a B-tree iterator or a set-layout iterator (one branch per
step, taken the same way for the whole scan). The bulk paths that write a
relation directly (`souffle::bulk::merge`, `Group::merge`, flushes, and the head
check that drains deferred candidates) check the mode first. The type can switch
only at a merge, and nothing reads or writes the relation then, so no reader
ever sees both modes. A switched relation is written only through `mergeFrom`
(merges) or single inserts (flushes, which do not happen in practice: the full
relation of a recursive stratum is written only by the merge).
`SOUFFLE_SETLAYOUT_SWITCH_LOG=1` (or `SOUFFLE_SETLAYOUT_TIMES=1`) prints one
line per switch: tuples in the B-tree, tuples merged, index orders and seconds.

## The operations a relation must support, and how the layout serves them

The synthesiser calls these methods on a relation (see `generateTypeStruct`):

| operation | used by | set layout |
|---|---|---|
| `insert(t)` | rules writing a non-recursive relation, fact loading | under a mutex: key slot and element id by hash, demote the key if frozen, insert into the sorted young set |
| copy of a whole relation into `R` (`FOR t IN src INSERT INTO R`) | the merge of `@new` into the full relation | `mergeFrom(src)`: collect (slot, element) pairs, sort, merge each key's new elements into its young set in one pass, then close the round (generational pass) |
| `contains(t)` | total existence checks (`NOT R(...)` before insert into `@new`) | two hash lookups and a binary search in the key's set |
| `lowerUpperRange_<mask>` | index scans, partial existence checks (`!range.empty()`), aggregates | one route per mask, below |
| `begin/end`, `partition()` | scans, parallel scans, writing outputs | walk key slots in order, each with its set; `partition()` splits the slot range |
| `range.partition()` | parallel index scans | splits the range's list of (key, set span) entries |
| `size`, `empty` | emptiness checks, loop exits, `LogSize` | tuple counter |
| `purge()` | clearing temporaries and intermediates | drops everything |
| swap | `@delta` / `@new` only | never applies: those are B-trees |
| erase | subsumption | not supported (needs `btree_delete`) |

### Searches

The index analysis gives the searches (masks) a relation must answer. For a
non-B-tree representation Soufflé only binds columns by equality (`MakeIndex`
does not index inequalities), so a mask is a set of equality-bound columns. The
layout picks a route per mask when the relation is built:

| bound columns | route | cost |
|---|---|---|
| all key columns | key hash lookup; if all payload is bound too, binary search for the element; else filter the set on bound payload columns | O(1) + O(log s) or O(s) |
| all payload columns, part of the key | element hash lookup, then its holders via the reverse index, filtered on bound key columns | O(holders) |
| part of the key (any payload) | projection hash index on the bound key columns -> slots, each with its whole set, filtered on bound payload columns | O(matching keys x set size) |
| part of the payload, no key column | projection hash index on the bound payload columns -> elements -> holders | O(matching elements x holders) |
| nothing | full scan | O(tuples) |

For `VarPointsTo` the analysis asks for `1111` (contains), `0011` (key),
`0001` (`var` only: key projection) and `0100` (`value` only: element
projection and reverse index).

Projection indexes are append-only hash tables from projected values to the
list of matching slots or elements (keys and elements are never removed before
`purge`). The reverse index is built only when some mask needs it.

No search allocates. A range is a small value: a key search holds its one
(key, set span) entry; a partial-key search points at the projection group's
slot list; a payload search points at the element (or the projection group's
element list) and walks its holders lazily: the frozen sets that contain it,
the keys of each set that still hold it, then its young keys. `partition()`
splits the outer list (slots, elements, or the units of one element).

### Semi-naive evaluation with young and old generations

Soufflé's loop for a recursive relation `R` is:
rules read `R` and `@delta_R` and insert into `@new_R` (guarded by
`NOT (t) IN R`); exit if all `@new` are empty; merge `@new_R` into `R`; swap
`@delta_R` and `@new_R`; clear `@new_R`.

- `@delta_R` and `@new_R` stay B-trees, so the rules, the insert buffers and the
  partitioned merges of the combined branch work on them as before.
- The merge into `R` becomes `R->mergeFrom(*@new_R)`. It is the round
  boundary: no other thread touches `R` there. It runs in parallel (merges of
  at least `SOUFFLE_SETLAYOUT_PAR_MIN` tuples, default 4096):
  1. threads read `@new_R`'s partitions and look up key slots and element ids
     (read-only);
  2. tuples with a new key or element are numbered serially (the hash tables
     grow);
  3. each thread owns the keys of every T-th block of 64 slots: it sorts its
     (slot, element) pairs and merges them into its keys' young sets, demoting
     frozen keys as needed;
  4. shared counters and reference counts are updated serially;
  5. each thread appends the young reverse-index entries of the elements it
     owns.
- `mergeFrom` ends with the generational pass:
  - a young key whose last change is at least `age` merges old is frozen;
  - its set is looked up in the pool by fingerprint and compared element by
    element; an equal set is shared, else a new frozen set is created;
  - the key's young storage is freed, so memory is actually returned;
  - the young reverse lists of the frozen keys' elements are pruned (in
    parallel);
  - when dead frozen sets (held by no key) reach a quarter of the arena, they
    are freed: the arena is compacted, the intern table rebuilt, and they are
    removed from the reverse index. Dead sets can still be revived by interning
    until then.
- A frozen key that gains an element is demoted: its set is copied into young
  storage and its reference to the frozen set is dropped.
- `age` defaults to 8 (`SOUFFLE_SETLAYOUT_AGE`; chosen by the sweep below); `SOUFFLE_SETLAYOUT_GC=off`
  keeps every key young (for comparison).
- `SOUFFLE_SETLAYOUT_POLICY`: `fixed` (default) freezes after `age` unchanged
  merges; `sticky` never freezes a key again once it was demoted; `double`
  doubles a key's age with each of its demotions.

### Age sweep on sunflow 1-object-sensitive

All three `VarPointsTo` relations set-layout, 4 threads, cores 16-31 (shared
with other work, so no times). Every run's 28 outputs have the same row sets as
Soufflé 2.4.1. "VPT" is `VarPointsTo`; demotions are frozen keys that changed
again.

| policy, age | peak RSS (MB) | VPT peak young entries | VPT demotions | demotions, all 3 | VPT young keys at end | VPT live sets at end | VPT structure, peak / end (MB) |
|---|---|---|---|---|---|---|---|
| fixed 2 | 2329 | 10,370,401 | 818,124 | 1,058,866 | 1 | 12,548 | 201 / 101 |
| fixed 4 | 2382 | 11,590,556 | 520,410 | 676,367 | 1 | 12,548 | 201 / 89 |
| fixed 8 | 2294 | 12,225,151 | 296,194 | 386,933 | 3 | 12,548 | 206 / 83 |
| fixed 16 | 2382 | 12,566,158 | 161,056 | 210,425 | 16 | 12,548 | 232 / 80 |
| fixed 32 | 2432 | 13,030,471 | 82,032 | 107,746 | 85 | 12,548 | 264 / 85 |
| sticky 2 | 2791 | 14,505,670 | 143,750 | 184,487 | 143,751 | 9,645 | 396 / 396 |
| double 2 | 2413 | 12,685,371 | 345,967 | 448,137 | 1,073 | 12,545 | 235 / 149 |

(Plain B-trees, same branch: peak RSS 4214 MB.) This sweep ran before dead
sets were freed, so the end sizes include about 7.5 MB of dead sets at age 2.

- Demotions fall about 2x per doubling of the age; peak young entries rise
  slowly (10.4M to 13.0M of 15.3M tuples). Peak RSS hardly moves: the process
  peak is set by the other relations.
- `sticky` keeps 144k keys young for good and ends 4x larger. `double` leaves
  1,073 keys young and still demotes more than `fixed 8`.
- `fixed 8` is the best trade-off on this data and is the default.

Non-recursive set-layout relations are filled by single inserts and are not
frozen (no round boundary is emitted for them yet).

### Fingerprints (for batch-skip)

A set's fingerprint is the wrapping sum of `mix64(e)` over its element ids. It
is order-independent, so young sets keep it up to date per insert.

- `keyFingerprint(keyValues)`: the fingerprint of a key's set (0 if absent).
  Equal sets have equal fingerprints; equal fingerprints mean equal sets with
  high probability.
- `keySetId(keyValues)`: the frozen set id of a key, or `NONE` while young.
  Equal set ids guarantee equal sets.
- `setFingerprint(setId)`, `slotFingerprint(slot)`.

Element ids are local to one relation, so fingerprints compare sets of the
same relation only.

### Thread safety

- Reads (`contains`, ranges, iteration, partitions) do not write and may run
  concurrently.
- `insert` takes one mutex per relation. Rules that write a non-recursive
  set-layout relation from a parallel loop therefore serialise on it.
- `mergeFrom` and the generational pass run at a statement boundary; their
  parallel parts touch disjoint keys (blocks of 64 slots per thread) and
  disjoint elements, and everything shared is updated serially.
- Reads never overlap writes of the same relation: a recursive relation is
  written only through `@new` during the loop; a non-recursive relation is not
  read by its own rules; output stores that run asynchronously read a relation
  that is complete.
- The generational pass could later run on a background thread, building the
  new frozen sets on the side and swapping them in at the next round boundary.
  The prototype runs it synchronously.

### Exact equality with plain Soufflé

The relation keeps set semantics over full tuples:

- every (key, element) pair is stored once: keys and elements are unique by
  hash and full comparison, and sets are strictly sorted;
- interning shares only sets that compare equal element by element (the
  fingerprint only selects candidates);
- every route returns exactly the tuples whose bound columns equal the search
  values, each once: holders of an element are found through frozen sets that
  are alive and whose key still points to them, plus young keys, and a key is
  either young or frozen, never both;
- freezing and demotion change where a pair is stored, never which pairs exist.

`SetLayoutRelation::check()` verifies these invariants and is run by the unit
test after every round. Output files list the same rows as B-tree relations
but in a different order (key-slot order, not sorted).

## Timing

Setup: ursa (AMD EPYC 9555), cpus 32-47 (two 8-core L3 groups), their SMT
siblings 160-175 idle, `numactl -m 0`, `OMP_WAIT_POLICY=passive`,
`--io-jobs=16`, mimalloc, join plans. Median of 3 runs each, interleaved. Before
every run a guard waited until 32-47 and 160-175 were idle (it waited 15 times
for short unrelated jobs). Set layout: `VarPointsTo`, `OptArgVarPointsTo` and
`OptRetVarPointsTo` declared `setlayout(?ctx, ?var)`, default policy (fixed,
age 8). "Plain combined" is the `combined` branch binary of
docs/parallel-eval.md; "branch, no qualifier" is this branch on the same
program without the qualifier. "Outputs equal": runs whose 28 output relations
have the same row sets as Soufflé 2.4.1.

#### sunflow 1-object-sensitive

| configuration | threads | runs | wall median (s) | wall min-max | peak RSS median (MB) | cpu median (s) | outputs equal |
|---|---|---|---|---|---|---|---|
| plain combined | 1 | 3 | 62.0 | 61.8-62.7 | 5583 | 86 | 3/3 |
| branch, no qualifier | 1 | 3 | 62.3 | 62.3-62.7 | 5540 | 86 | 3/3 |
| set layout (3 relations) | 1 | 3 | 55.3 | 54.8-55.4 | 3775 | 80 | 3/3 |
| plain combined | 16 | 3 | 14.5 | 14.4-14.7 | 5852 | 138 | 3/3 |
| branch, no qualifier | 16 | 3 | 14.6 | 14.4-14.8 | 5770 | 138 | 3/3 |
| set layout (3 relations) | 16 | 3 | 15.6 | 15.6-15.8 | 3998 | 128 | 3/3 |

#### spring, context-insensitive

| configuration | threads | runs | wall median (s) | wall min-max | peak RSS median (MB) | cpu median (s) | outputs equal |
|---|---|---|---|---|---|---|---|
| plain combined | 1 | 3 | 85.5 | 85.5-85.9 | 7555 | 116 | 3/3 |
| branch, no qualifier | 1 | 3 | 85.8 | 85.2-86.2 | 7396 | 116 | 3/3 |
| set layout (3 relations) | 1 | 3 | 80.0 | 79.2-80.3 | 4713 | 111 | 3/3 |
| plain combined | 16 | 3 | 16.4 | 16.3-16.4 | 7949 | 167 | 3/3 |
| branch, no qualifier | 16 | 3 | 16.5 | 16.3-16.6 | 7884 | 167 | 3/3 |
| set layout (3 relations) | 16 | 3 | 19.5 | 19.2-19.7 | 5101 | 162 | 3/3 |

#### spring 2-type-sensitive+heap (memory case)

| configuration | threads | runs | wall median (s) | wall min-max | peak RSS median (MB) | cpu median (s) | outputs equal |
|---|---|---|---|---|---|---|---|
| plain combined | 16 | 3 | 47.6 | 47.0-47.6 | 15856 | 479 | 3/3 |
| set layout (3 relations) | 16 | 3 | 48.2 | 48.2-48.3 | 7425 | 417 | 3/3 |

- Peak memory falls by 32% (sunflow), 36 to 38% (spring CI) and 53% (spring
  2typeH: 15.9 GB to 7.4 GB).
- At 1 thread set layout is faster: 11% on sunflow, 6% on spring CI.
- At 16 threads it is slower: 7% on sunflow, 19% on spring CI; on spring 2typeH
  it is 1% slower while using 13% less CPU time.
- Without the qualifier the branch runs as fast as plain combined, so the
  changes cost nothing when unused.

### Closing the 16-thread gap

Phase timers (`SOUFFLE_SETLAYOUT_TIMES=1`, printed per relation at exit) on
spring CI at 16 threads, summed over 405 merges, before the fix:

| phase | VarPointsTo (s) | OptArgVarPointsTo (s) |
|---|---|---|
| lookup (parallel) | 0.08 | 0.03 |
| numbering new keys and elements (serial) | 0.21 | 0.04 |
| merge into young sets (parallel) | 0.62 | 0.21 |
| young reverse entries (parallel) | 0.16 | 0.05 |
| promotion and interning (serial) | 0.15 | 0.04 |
| pruning the young reverse lists | **2.59** | **0.54** |
| freeing dead sets | 0.06 | 0.03 |

The pruning was the gap: after each round it rescanned the whole young reverse
list of every element of every frozen key, and popular elements have long
lists. `perf` showed no set-layout iterator or search among the top symbols
(they are inlined into the rules); the profiles of plain and set layout differ
mainly in `std::merge` (the merge phase, 2.2%).

The fix: young reverse entries carry the key's generation (bumped each time the
key becomes young again). An entry is valid while its key is young in that
generation; stale entries are skipped on read and removed by one parallel pass
over all lists when they exceed 1/8 of the live entries plus 65,536
(`SOUFFLE_SETLAYOUT_STALE_DIV`). The pruning phase fell from 2.59 s to 0.03 s.
The cost is memory: an entry is 8 bytes instead of 4, and stale entries wait for
the next compaction.

The other candidate fixes (parallel numbering, a sharded intern table, running
promotion on a background thread) would save at most the 0.25 s of numbering
and 0.19 s of promotion summed over the whole run, so they were not done.

Re-timed at 16 threads, same setup and guard, median of 3:

| case | plain combined: wall (s) / peak RSS (MB) | set layout: wall (s) / peak RSS (MB) | wall | memory | outputs equal |
|---|---|---|---|---|---|
| sunflow 1-obj | 14.6 / 5787 | 13.8 / 4160 | -5% | -28% | 6/6 |
| spring CI | 16.6 / 7807 | 16.5 / 5376 | -1% | -31% | 6/6 |
| spring 2typeH | 47.6 / 15840 | 39.5 / 8394 | -17% | -47% | 6/6 |

Set layout is now no slower than plain combined at 16 threads. The memory
saving is a few points smaller than before the fix (spring CI 36% -> 31%,
2typeH 53% -> 47%), from the larger young reverse entries.

## Heavy benchmark

### Which relations

Keys vs distinct sets on spring CI (final outputs, offline count; "stored" =
keys + entries of the distinct sets):

| relation | keys | tuples | keys | distinct sets | tuples per stored entry |
|---|---|---|---|---|---|
| InstanceFieldPointsTo | sig, basehctx, basevalue | 1,364,302 | 16,428 | 2,523 | 27.8 |
| InstanceFieldPointsTo | sig | 1,364,302 | 4,362 | 3,844 | 1.1 |
| ArrayIndexPointsTo | basehctx, basevalue | 208,359 | 1,062 | 503 | 17.4 |
| OptArgVarPointsTo | ctx, var | 4,640,290 | 53,754 | 7,457 | 19.6 |
| OptRetVarPointsTo | ctx, var | 1,335,417 | 11,666 | 3,228 | 28.5 |
| LoadHeapInstanceField | ctx, to, sig | 162,324 | 33,974 | 3,142 | 3.0 |
| StaticFieldPointsTo | sig | 7,053 | 3,394 | 1,265 | 1.3 |
| CallGraphEdge | callerCtx, invocation | 155,367 | 93,725 | 18,982 | 1.3 |

The heavy sweep marks five relations in every program: `VarPointsTo`,
`OptArgVarPointsTo`, `OptRetVarPointsTo` (keys `?ctx, ?var`),
`InstanceFieldPointsTo` (keys `?sig, ?basehctx, ?basevalue`) and
`ArrayIndexPointsTo` (keys `?basehctx, ?basevalue`).

### Results

Every case the heavy benchmark finished (35), 16 threads, cpus 32-47,
`numactl -m 0`, `--io-jobs=16`, the same idle guard as above. Median of 3 runs
for cases whose plain run takes under 10 minutes, 1 run otherwise. Plain is the
heavy benchmark's own `new` binary (the `combined` branch). "Equal": set-layout
runs whose 28 output relations have the same row sets as plain and as the heavy
benchmark's reference. The jython and alfresco programs use Doop's
`--choice-bound` (a choice-domain relation), so even plain runs differ from one
another and equality cannot be checked by hash.

| case | runs | plain wall (s) | plain RSS (GB) | set layout wall (s) | set layout RSS (GB) | wall | RSS | equal | FlowLog wall (s)* | FlowLog RSS (GB)* |
|---|---|---|---|---|---|---|---|---|---|---|
| avrora-2typeH | 3 | 9.1 | 3.4 | 9.2 | 3.2 | +1% | -5% | 3/3 | 12.8 | 3.4 |
| zxing-2typeH | 3 | 9.7 | 3.5 | 9.7 | 3.1 | -0% | -12% | 3/3 | 13.5 | 3.6 |
| avrora-1cs | 3 | 10.5 | 4.9 | 10.8 | 4.0 | +3% | -18% | 3/3 | 14.2 | 4.8 |
| sunflow-2typeH | 3 | 10.6 | 3.7 | 10.6 | 3.2 | -0% | -12% | 3/3 | 14.1 | 3.9 |
| zxing-1cs | 3 | 12.0 | 5.5 | 12.2 | 4.1 | +2% | -27% | 3/3 | 15.8 | 5.8 |
| pmd-2typeH | 3 | 13.5 | 5.1 | 13.7 | 4.3 | +1% | -16% | 3/3 | 17.9 | 5.1 |
| sunflow-1cs | 3 | 14.2 | 6.6 | 14.0 | 4.4 | -1% | -34% | 3/3 | 19.0 | 7.3 |
| pmd-1cs | 3 | 15.3 | 7.1 | 15.3 | 5.1 | +0% | -27% | 3/3 | 20.3 | 7.2 |
| xalan-2typeH | 3 | 18.2 | 6.8 | 18.3 | 5.4 | +0% | -21% | 3/3 | 23.0 | 7.9 |
| avrora-2objH | 3 | 18.6 | 5.6 | 16.7 | 5.0 | -10% | -11% | 3/3 | 25.9 | 5.4 |
| zxing-2objH | 3 | 19.7 | 5.6 | 17.8 | 4.8 | -10% | -13% | 3/3 | 27.4 | 5.3 |
| fop-2typeH | 3 | 22.5 | 7.4 | 22.2 | 6.1 | -1% | -17% | 3/3 | 27.3 | 7.2 |
| sunflow-2objH | 3 | 23.0 | 5.9 | 20.4 | 5.3 | -12% | -11% | 3/3 | 31.4 | 6.0 |
| xalan-1cs | 3 | 24.8 | 12.1 | 23.9 | 7.7 | -4% | -36% | 3/3 | 30.1 | 12.0 |
| pmd-2objH | 3 | 27.5 | 7.7 | 24.1 | 6.6 | -12% | -15% | 3/3 | 34.9 | 7.4 |
| graphchi-2typeH | 3 | 29.2 | 8.9 | 29.0 | 8.4 | -1% | -5% | 3/3 | 32.8 | 10.1 |
| lucene-1cs | 3 | 29.4 | 13.7 | 30.8 | 7.5 | +5% | -45% | 3/3 | 37.9 | 16.3 |
| batik-1cs | 3 | 29.8 | 14.1 | 30.8 | 8.1 | +3% | -42% | 3/3 | 39.1 | 15.9 |
| graphchi-1cs | 3 | 30.4 | 10.7 | 30.2 | 8.9 | -1% | -17% | 3/3 | 34.3 | 10.2 |
| jython-1cs | 3 | 34.7 | 9.3 | 35.0 | 8.8 | +1% | -5% | n/a: choice-domain, plain differs run to run | - | - |
| batik-2typeH | 3 | 35.5 | 14.1 | 34.9 | 10.0 | -2% | -29% | 3/3 | 46.2 | 16.2 |
| fop-1cs | 3 | 42.5 | 18.3 | 39.0 | 10.4 | -8% | -43% | 3/3 | 49.2 | 21.6 |
| jython-2typeH | 3 | 46.4 | 10.1 | 46.4 | 8.8 | -0% | -12% | n/a: choice-domain, plain differs run to run | - | - |
| spring-2typeH | 3 | 48.0 | 15.4 | 39.0 | 7.9 | -19% | -49% | 3/3 | 62.5 | 20.6 |
| spring-1cs | 3 | 48.1 | 25.5 | 46.6 | 10.5 | -3% | -59% | 3/3 | 65.8 | 32.4 |
| lucene-2typeH | 3 | 50.5 | 19.7 | 48.5 | 9.0 | -4% | -55% | 3/3 | 84.9 | 28.4 |
| batik-2objH | 3 | 68.7 | 26.6 | 62.8 | 21.2 | -8% | -20% | 3/3 | 82.8 | 27.1 |
| h2-1cs | 3 | 173.8 | 49.4 | 137.7 | 31.6 | -21% | -36% | 3/3 | 180.9 | 60.6 |
| spring-2objH | 3 | 211.0 | 28.3 | 148.1 | 16.4 | -30% | -42% | 3/3 | 196.8 | 37.2 |
| eclipse-1cs | 3 | 288.4 | 83.3 | 227.7 | 40.3 | -21% | -52% | 3/3 | 260.1 | 112.4 |
| alfresco-1cs | 3 | 303.3 | 59.2 | 302.7 | 50.9 | -0% | -14% | n/a: choice-domain, plain differs run to run | - | - |
| eclipse-2typeH | 3 | 339.4 | 118.2 | 291.1 | 42.9 | -14% | -64% | 3/3 | 467.0 | 159.5 |
| alfresco-2typeH | 3 | 461.5 | 57.2 | 498.8 | 46.2 | +8% | -19% | n/a: choice-domain, plain differs run to run | - | - |
| h2-2typeH | 1 | 1534.6 | 297.5 | 1068.3 | 148.5 | -30% | -50% | 1/1 | 1322.5 | 389.4 |
| lucene-2objH | 1 | 2868.1 | 436.8 | 1840.8 | 148.2 | -36% | -66% | 1/1 | - | - |
* FlowLog: one run from the heavy benchmark (cpus 64-127, numactl -m 1), not re-run here.

- Memory falls in every case: 5% to 66%. It falls most where `VarPointsTo`
  dominates: lucene 2objH 437 GB -> 148 GB, h2 2typeH 298 GB -> 149 GB,
  eclipse 2typeH 118 GB -> 43 GB, spring 1cs 25.5 GB -> 10.5 GB.
- Wall time: from 8% slower (alfresco 2typeH) to 36% faster (lucene 2objH).
  Cases under 20 s are between 10% faster and 3% slower; every case above 100 s
  except alfresco is 14% to 36% faster.
- Against FlowLog (one run each from the heavy benchmark, on cpus 64-127, so
  only a rough comparison): set layout is faster in every case FlowLog
  finished and uses less memory in all of them.

## Automatic choice: results

`--auto-setlayout` on sunflow 1-obj, spring CI and sunflow 2objH (heavy program
A-2objH). First pass: rule text only; second pass: the same with the verdicts
of one run of the first-pass binary (`--auto-setlayout-verdicts`). All runs'
28 outputs equal the references.

| program | first pass marks | verdict rejects | kept |
|---|---|---|---|
| sunflow 1-obj | 27 | 11 | 16 |
| spring CI | 46 | 27 | 19 |
| sunflow 2objH | 27 | 10 | 17 |

Against the manual choice:

| relation | manual keys | automatic keys | ratio on spring CI (verdict) |
|---|---|---|---|
| VarPointsTo | ctx, var | ctx, var (same) | 38.3 |
| OptArgVarPointsTo | ctx, var | ctx, var (same) | 19.6 |
| OptRetVarPointsTo | ctx, var | ctx, var (same) | 28.5 |
| ArrayIndexPointsTo | basehctx, basevalue | basehctx, basevalue (same) | 17.4 |
| InstanceFieldPointsTo | sig, basehctx, basevalue | hctx, value, sig, basehctx (payload: basevalue only) | 5.2 (manual split: 27.8) |

- The three `VarPointsTo` relations and `ArrayIndexPointsTo` get exactly the
  manual keys.
- `InstanceFieldPointsTo` gets a worse split. Its propagation rule copies
  `(basehctx, basevalue)` from `StoreHeapInstanceField` and `(hctx, value)` from
  `VarPointsTo` (a tie), and several mock-object rules copy only `basevalue`;
  the vote picks the latter. The verdict confirms it (ratio 5.2 >= 2), because
  the verdict checks only the split it is given, not alternatives.
- The automatic choice also marks relations the manual choice left alone, with
  high ratios on spring CI: `Instruction_Throws` (35), `ThrowPointsTo` (30),
  `OptStoreIntoArray` (93), `configuration.ContextRequest`/`ContextResponse`
  (6.5), `LoadHeapInstanceField` (3.0) and a few small ones.
- The verdict rejects relations whose sets are not shared, for example
  `CallGraphEdge`, `ReachableContext` and `OptArgAssign` (one element per key,
  ratio 1.0), and empty ones.

Not yet measured: the speed of the automatic choice on the timing cores. The
second-pass correctness runs (cpus 16-31, shared with builds and tests) took
16.1 s on sunflow 1-obj and 20.5 s on spring CI at 16 threads; the timed manual
choice took 13.8 s and 16.5 s on idle cores. The conditions differ, so this is
only a hint that marking 16-19 relations, several of them small, may cost more
than it saves. A stricter verdict (higher ratio, a minimum size) is the next
thing to try, then a timed comparison.

### Adaptive choice: results (sl-auto, 19 Dec 2026)

Installed build ~/opt/souffle-slauto, node 1, 16 threads unless noted, "base" = same build without
--auto-setlayout. Raw rows: ~/combined/slauto-work/results.tsv. All hashes equal to base.

| case | base wall (runs) | adaptive wall (runs) | base / adaptive peak | switched |
|---|---|---|---|---|
| kafka C-ci-nout 16T | 172.4 (173.0 172.4 171.4 173.2) | 181.1 (179.0 185.5 177.7 181.1) | 200-206 / 162-176 GB | IFPT only |
| kafka C-ci-nout 64T | 83.5 (79.4 87.5 83.7) | 95.2 (100.0 87.9 97.8) | 201-207 / 152-157 GB | IFPT only |
| spring A-2objH | 41.3 (40.8 41.2 42.4 40.9) | 42.5 (43.1 43.0 42.7 41.2) | 18.2 / 18.3 GB | none |
| eclipse A-ci | 27.7 | 26.3 | 13.6 / 13.8 GB | none |
| lucene B-2typeH | 23.1 | 22.3 | 12.0 / 12.0 GB | none |
| xalan B-2objH | 18.0 | 18.3 | 9.6 / 9.5 GB | none |

Kafka: the switch runs once, at the merge of the 1.47 billion tuple delta into IFPT (241.9 million
tuples), 27-30 s for convert+merge. Up to that round the run matches static IFPT-only; afterwards
each of the ~1000 small rounds pays the set-layout fixed cost (about 24 ms a round, mostly merge
and reverse-index adds), which costs more than the B-tree it replaced. Peak drops by 25-40 GB but
wall rises 5% at 16 threads and 14% at 64. Turning mi_collect off after the switch did not help
(184.4, 184.3 s). Spring: no switch, yet +2.9% wall and +2.5% CPU over 4 runs: the hybrid type's
dispatch costs something even in B-tree mode. Verdict: fails the bars (kafka wall, kafka peak at
16T in one run, spring wall); not a default.

### Adaptive choice: cheaper rounds (sl-round, 19 Dec 2026)

Commits f06553f72 and 7d78e2b3b on sl-auto. Installed build ~/opt/souffle-slround, node 1. Raw rows:
~/combined/slround-work/results.tsv (`f-*` against release22, `g-*` against the same branch without
--auto-setlayout). All output hashes equal to base in every run.

What made sl-auto slow on kafka, and what changed:

1. **Demotion copied the frozen set.** A change to a frozen key copied its whole set into young
   storage and added a young reverse entry per element. Kafka re-demoted the same ~104,700 keys every
   few rounds, 2 s a time (merge 0.45 s, reverse adds 1.8 s). Now a demoted key keeps its frozen set
   as a *base* (still referenced, still found through the set's key list in the reverse index) and
   young storage holds only the elements added since; reads see two sorted runs. The two runs are
   merged when the key is frozen again (in parallel in the generational pass).
2. **Young merges allocated per key and round.** They now merge in place from the back.
3. **Reverse-list compaction shrank lists to fit**, so the next pushes copied whole lists. It now
   keeps a quarter of slack.
4. **The switch filled young keys.** The switch round now freezes every key at once
   (`fillFrozen`, no young reverse entries), and a merge whose misses pass 2^20 per thread stops
   copying them and scans the source again after creating the new rows
   (`SOUFFLE_SETLAYOUT_MISS_CAP`). Large merges bucket (slot, element) pairs by slot instead of
   sorting them. Switch round 29.8 s -> 21.5 s; peak 160-167 -> 138-144 GB.
5. **The iteration-394 stall** (5.7-10 s on 16 threads against 0.13 s on the B-tree) was not the
   merge: a rule search on IFPT binding part of the key and all of the payload walked long set key
   lists through the reverse index (78% of samples in the iterator). Such searches now take the
   shorter of the element's holders and the key-projection group, binary-searching the element in
   each key of the group.
6. **Dispatch cost with nothing switched.** The generated members inlined the set-layout path and
   stopped being inlined themselves; they now call cold out-of-line paths (`hyb.contains`, ...).

Set-layout time after the switch on kafka 16T: 23.5 s -> 4.3 s over 1,010 rounds.

Against release22 (base = release22 without --auto-setlayout), 3 alternating pairs, wall s:

| case | base | adaptive | median | base / adaptive peak |
|---|---|---|---|---|
| kafka C-ci-nout 16T | 166.7 168.9 167.9 | 139.7 139.1 140.2 | -16.8% | 203-205 / 139-143 GB |
| kafka C-ci-nout 64T | 74.4 72.8 71.7 | 62.9 63.2 63.2 | -13.2% | 202-207 / 138-144 GB |
| spring A-2objH 16T | 40.3 40.3 40.5 | 40.8 40.5 40.8 | +1.3% | 18 / 18 GB |
| spring A-2objH 64T | 22.7 24.7 23.6 | 24.2 23.5 24.4 | +2.4% | 21 / 21 GB |
| eclipse A-ci 16T | 25.7 25.7 24.9 | 26.6 26.1 25.3 | +1.3% | 14 / 14 GB |
| lucene B-2typeH 16T | 22.1 21.9 22.0 | 22.1 22.1 22.1 | +0.4% | 12 / 12 GB |
| xalan B-2objH 16T | 17.5 17.5 17.0 | 17.9 17.4 17.4 | -0.3% | 9.6 / 9.6 GB |

Nothing switches outside kafka, so the small-program differences above mix branch lineage with
adaptive overhead. Same branch without --auto-setlayout as base:

| case | base | adaptive | median | CPU median |
|---|---|---|---|---|
| spring A-2objH 64T (5 pairs) | 22.8 22.3 22.2 22.2 24.1 | 22.2 22.6 22.8 22.2 22.8 | +1.3% | 896 / 891 s |
| eclipse A-ci 16T (3 pairs) | 24.9 24.8 25.4 | 24.5 25.3 24.9 | +0.3% | 295 / 294 s |

ctest (set-layout and batchskip, 47 tests) passes. Verdict: all bars met (kafka wall and peak at
16T and 64T; small programs within 2%), with the spring 64T release22 comparison settled by the
same-branch pairs. Adaptive set layout can become the default for `--auto-setlayout` builds.

## What the prototype does not do yet

- Young sets are sorted vectors (one heap block per young key), frozen sets
  sorted runs in one arena. No bitset or Roaring containers. Single inserts into
  a large young set cost O(set size).
- Interning and promotion (the generational pass apart from the reverse-list
  pruning) are serial.
- A key with a very large set is one partition chunk in parallel scans.
- No interpreter support (the interpreter uses B-trees).
- The combined branch's partitioned merge and insert buffers do not apply to a
  set-layout destination (it has its own parallel merge; they still apply to
  its `@new`).

## Lessons from the brie test, and how this design answers them

Declaring the three `VarPointsTo` relations `brie` made Doop 1.4 to 4.2 times
slower with equal output (ursa `~/combined/brie/`). The causes and the answers
here:

1. **Sparse values.** Brie indexes the raw values; `value` is a symbol id, not
   dense. Here every relation numbers its own payload tuples densely (`elems`),
   and sets hold those ids.
2. **Iteration and range scans** cost brie most (sparse-array iterators,
   `getBoundaries`). Here a key's set is a contiguous sorted array (young vector
   or arena run); iterating it is a pointer walk. No search allocates: a
   search that binds the key costs one hash lookup; the others walk lists
   kept in the relation (projection groups, reverse lists) lazily.
3. **malloc/free.** Frozen sets share one arena (no allocation per set).
   Searches allocate nothing. Still allocating: young sets (one vector per
   young key; the merge swaps in a scratch buffer, so it reallocates at most
   once per key and round).
4. **Parallel paths.** `@new` and `@delta` stay B-trees, so per-thread insert
   buffers and partitioned merges still apply to them, and rules still run as
   parallel loops over the full relation (`partition()`). The merge of `@new`
   into the set-layout relation runs in parallel, split by key slot.
5. **Delta/new index orders.** Soufflé picks the `@delta`/`@new` indexes on
   their own searches (e.g. `[3,2,1,0]`, `[1,0,3,2]`), independent of the full
   relation's. Here they are separate B-tree relations with their own index
   selection; the set layout serves only the full relation's searches
   (`1111`, `0011`, `0001`, `0100` on sunflow), so the orders never need to
   agree.

## Switches

| switch | effect |
|---|---|
| `setlayout(k1, .., kn)` (relation qualifier) | store the relation as keys -> sets |
| `SOUFFLE_SETLAYOUT_AGE=n` (run time) | rounds a key must stay unchanged before it is frozen (default 8) |
| `SOUFFLE_SETLAYOUT_GC=off` (run time) | never freeze |
| `SOUFFLE_SETLAYOUT_POLICY=fixed\|sticky\|double` (run time) | when keys are frozen again after a demotion (default fixed) |
| `SOUFFLE_SETLAYOUT_PAR_MIN=n` (run time) | smallest merge that runs in parallel (default 4096) |
| `SOUFFLE_SETLAYOUT_STALE_DIV=n` (run time) | compact the young reverse lists when stale entries exceed live/n + 65,536 (default 8) |
| `--auto-setlayout` (souffle) | choose set-layout relations and keys from the rule text |
| `--auto-setlayout-verdicts=FILE` (souffle) | with `--auto-setlayout`: skip relations rejected in FILE |
| `--auto-setlayout-static` (souffle) | with `--auto-setlayout`: every candidate is set layout from the start (the old choice) |
| `SOUFFLE_SETLAYOUT_ADAPTIVE_MIN_ORDERS=n` (compile time) | index orders a candidate needs to be switchable (default 2) |
| `SOUFFLE_SETLAYOUT_ADAPTIVE_LOG=1` (compile time) | print which candidates are switchable and why the others are not |
| `SOUFFLE_SETLAYOUT_SWITCH_GB=x` (run time) | switch a switchable relation when tuples x arity x 4 bytes x index orders reaches x GiB (default 32; `off` = never) |
| `SOUFFLE_SETLAYOUT_SWITCH_LOG=1` (run time) | one line per switch on stderr |
| `SOUFFLE_SETLAYOUT_SWITCH_COLLECT=0` (run time) | do not call `mi_collect` after a switch |
| `SOUFFLE_SETLAYOUT_MISS_CAP=n` (run time) | misses a merge thread keeps before it rescans the source instead (default 1,048,576) |
| `SOUFFLE_SETLAYOUT_VERDICT=FILE` (run time) | append sample and final verdicts (keys, distinct sets, ratio) to FILE |
| `SOUFFLE_SETLAYOUT_SAMPLE_ROUND=n`, `SOUFFLE_SETLAYOUT_MIN_RATIO=x` (run time) | merge of the sample verdict (default 32); ratio needed to confirm (default 2) |
| `SOUFFLE_SETLAYOUT_TIMES=1` (run time) | print per-phase merge and GC times of each set-layout relation at exit |
| `SOUFFLE_SETLAYOUT_LOG=all` or `=<name part>` (run time) | one line per round on stderr: tuples, keys, elements, young/old keys, young entries, live, dead and freed sets, arena size, promotions and demotions, bytes |

## Tests

- `test_setlayout` (unit): random rounds with single inserts and merges at ages
  0, 1, 2 and 5 against `std::set`; `contains`, all 16 masks, scans,
  partitions, emptiness, the invariants, fingerprints, purge; parallel reads
  and parallel inserts.
- `evaluation/setlayout`: a small points-to program with three set-layout
  relations (recursive, non-recursive, input; keys not a prefix) that uses every
  route. The interpreted run (B-trees) and the compiled run (set layout) must
  give the same outputs.
- `evaluation/setlayout_auto`: the same program without qualifiers, with
  `.pragma "auto-setlayout"` and `.pragma "auto-setlayout-static"`; checks the
  chosen relations (stderr) and outputs.
- `evaluation/setlayout_adaptive`: the same program with equality searches only
  and the adaptive choice (`VarPointsTo` switchable, nothing switches at the
  default threshold); outputs must equal the interpreter's. The switch itself
  was checked by hand on the same program with `SOUFFLE_SETLAYOUT_SWITCH_GB=0`
  (switch at the first merge) and `=0.000001` (switch mid-run, from a non-empty
  B-tree) with `SOUFFLE_SETLAYOUT_ADAPTIVE_MIN_ORDERS=1`: all 11 outputs equal the
  interpreter's.
- `semantic/setlayout_keys`: the qualifier's errors.
