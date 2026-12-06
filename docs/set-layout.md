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

### Semi-naive evaluation with young and old generations

Soufflé's loop for a recursive relation `R` is:
rules read `R` and `@delta_R` and insert into `@new_R` (guarded by
`NOT (t) IN R`); exit if all `@new` are empty; merge `@new_R` into `R`; swap
`@delta_R` and `@new_R`; clear `@new_R`.

- `@delta_R` and `@new_R` stay B-trees, so the rules, the insert buffers and the
  partitioned merges of the combined branch work on them as before.
- The merge into `R` becomes `R->mergeFrom(*@new_R)`. It is the round
  boundary: no other thread touches `R` there.
- `mergeFrom` ends with the generational pass:
  - a young key whose last change is at least `age` merges old is frozen;
  - its set is looked up in the pool by fingerprint and compared element by
    element; an equal set is shared, else a new frozen set is created;
  - the key's young storage is freed, so memory is actually returned;
  - the young reverse lists of the frozen keys' elements are pruned.
- A frozen key that gains an element is demoted: its set is copied into young
  storage and its reference to the frozen set is dropped.
- `age` defaults to 2 (`SOUFFLE_SETLAYOUT_AGE`); `SOUFFLE_SETLAYOUT_GC=off`
  keeps every key young (for comparison).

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
- `mergeFrom` and the generational pass run on the calling thread at a
  statement boundary.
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

## What the prototype does not do yet

- Young sets are sorted vectors (one heap block per young key), frozen sets
  sorted runs in one arena. No bitset or Roaring containers. Single inserts into
  a large young set cost O(set size).
- Searches through the reverse index or a projection index (`0100`, `0001` for
  `VarPointsTo`) build their list of (key, element span) entries up front, one
  allocation per search, also for `!range.empty()` existence checks. Searches
  that bind the whole key (`0011`, `1111`) allocate nothing.
- `mergeFrom` and the generational pass are single-threaded: the merge into the
  full relation does not use the partitioned merge of the combined branch.
- Dead frozen sets (no key holds them any more) are kept, not freed; the GC log
  reports them.
- A key with a very large set is one partition chunk in parallel scans.
- No interpreter support (the interpreter uses B-trees).
- The combined branch's partitioned merge and insert buffers do not apply to a
  set-layout destination (they still apply to its `@new`).

## Lessons from the brie test, and how this design answers them

Declaring the three `VarPointsTo` relations `brie` made Doop 1.4 to 4.2 times
slower with equal output (ursa `~/combined/brie/`). The causes and the answers
here:

1. **Sparse values.** Brie indexes the raw values; `value` is a symbol id, not
   dense. Here every relation numbers its own payload tuples densely (`elems`),
   and sets hold those ids.
2. **Iteration and range scans** cost brie most (sparse-array iterators,
   `getBoundaries`). Here a key's set is a contiguous sorted array (young vector
   or arena run); iterating it is a pointer walk. A search that binds the key
   costs one hash lookup and no allocation.
3. **malloc/free.** Frozen sets share one arena (no allocation per set; they
   are never freed). Still allocating: young sets (one vector per young key,
   reallocated as it grows), and the entry lists of projection and reverse
   searches. Both are candidates for arenas or thread-local buffers.
4. **Parallel paths.** `@new` and `@delta` stay B-trees, so per-thread insert
   buffers and partitioned merges still apply to them, and rules still run as
   parallel loops over the full relation (`partition()`). The merge of `@new`
   into the set-layout relation is serial; this is the main gap, and it can be
   split by key slot.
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
| `SOUFFLE_SETLAYOUT_AGE=n` (run time) | rounds a key must stay unchanged before it is frozen (default 2) |
| `SOUFFLE_SETLAYOUT_GC=off` (run time) | never freeze |
| `SOUFFLE_SETLAYOUT_LOG=all` or `=<name part>` (run time) | one line per round on stderr: tuples, keys, elements, young/old keys, young entries, live and dead sets, promotions and demotions, bytes |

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
