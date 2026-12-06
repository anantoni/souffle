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

### Automatic choice (not implemented)

Later the split can be chosen without a qualifier:

1. **From the rule text.** For a recursive relation `R`, a column is a payload
   candidate when every recursive rule for `R` copies it unchanged from a body
   atom of the same SCC (`VarPointsTo(hctx, value, ctx, to) :- ...,
   VarPointsTo(hctx, value, ctx2, from)` passes `hctx` and `value` through; `ctx`
   and `var` change). The rest are keys. Non-recursive rules (allocation sites)
   do not count: they only seed the sets.
2. **Confirmed by data.** On a sample (the first rounds, or a profile run),
   count keys and distinct sets. Use the layout only when distinct sets are far
   fewer than keys and the mean set size is large enough that sharing pays for
   the per-key overhead (about 40 bytes per key in this prototype).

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
- `semantic/setlayout_keys`: the qualifier's errors.
