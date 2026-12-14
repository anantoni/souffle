# Batch skip

Compiled programs can skip a whole "push" of a set of tuples along an edge when
the same set was already pushed into the same target. The decision is derived
from the RAM of each rule version. The engine knows nothing about the program.

Example (Doop):

```
VarPointsTo(?hctx, ?value, ?toCtx, ?to) :-
  OptArgVarPointsTo(?hctx, ?value, ?fromCtx, ?from),
  OptArgAssign(?toCtx, ?to, ?fromCtx, ?from, ?allowedType),
  Value_Type(?value, ?type), basic.SubtypeOf(?type, ?allowedType).
```

Many edges `(fromCtx, from) -> (toCtx, to, allowedType)` receive exactly the
same set of `(hctx, value)` pairs. The second and later pushes produce nothing
new. Batch skip notices the repeat and does not run the push.

## Terms

For a rule version with two joined atoms:

- **P**, the payload atom, and **E**, the edge atom.
- **route**: the columns joined between P and E by the index lookup.
- **payload columns**: the columns of P outside the route.
- **set** of a route value r: the payload columns of all P tuples with route r
  that the version reads (the delta of P when P is the delta atom, all of P
  when E is the delta atom).
- **key**: the columns of E outside the route that the rest of the rule reads.
- **activation**: one E tuple together with the set of its route.
- **gate**: a conjunct of the filters directly between or directly below the
  two scans that reads no payload column. Gates are checked once per activation.

The output of an activation is `{ head(s, k) : s in set, F(s, k) }`, where F
is everything else in the rule. It depends only on the set and the key.

## Rule

Skip an activation when an activation with the same key and an equal set has
already run (in any earlier iteration, or earlier in the same iteration, in
either the P-delta or the E-delta version of the same rule).

## When a rule version qualifies (`ram/utility/BatchSkip.cpp`)

The query has the shape

```
[IF conditions without tuple references]
FOR t0 IN @delta_X
  [IF conditions on t0]
  FOR t1 IN Y ON INDEX Y.c = t0.o, ... [, other columns = constants]
    rest, ending in exactly one plain INSERT into @new_H
```

and all of these hold:

1. One of t0, t1 is P, the other E. P is the atom whose non-route column
   appears first in the head. If neither atom has a head column, refuse.
2. Route columns are read only in gates. Every other node reads no route
   column of either atom. A conjunct that reads both a route column and a
   payload column is refused.
3. No positive read of a delta or new relation besides t0. Negated existence
   checks on delta relations are allowed (they are the semi-naive exclusions).
4. The relations of P and E occur nowhere else positively in the query.
   Negated checks are allowed (for example the check that the head tuple is
   not yet in H).
5. Only pure nodes: no `autoinc`, user-defined functors or aggregators,
   subroutine arguments or returns, erase, guarded insert, break or relation
   size. Intrinsic functors, records, constraints, aggregates with intrinsic
   aggregators, nested scans and negation are allowed.
6. P, E and H are not provenance, info or `btree_delete` relations. Profiling
   and provenance builds turn the feature off.
7. All versions of one rule that skip share one table, so they must agree on
   P, E, the payload columns and the route pairs. The key is the union of the
   key columns of these versions. Versions with another choice do not skip.

Negation and aggregates in F are fine: stratification puts their relations in
lower strata, so they do not change during the loop. Recursive positive atoms
in F are also fine (see the argument below).

## Why it is sound

Skipping only removes derivations, so nothing wrong is added. For
completeness, take any derivation `d = (p, e, g, f)` over the final database:
`p` in P, `e` in E, `g` the gate facts, `f` the facts of F. Semi-naive
evaluation enumerates `d` in the iteration J where its last fact arrives, in the
version whose delta atom holds a fact new in J (Soufflé excludes the deltas of
later atoms, so this is the last delta atom of `d`).

If that version is not a P or E version, it never skips. Otherwise `d` belongs
to an activation A = (e, S) with key k. If A ran, `head(d)` was derived. If A
was skipped, an activation A' = (e', S) with the same key k ran at an iteration
i' <= J. Take `s` = payload of `p`. Since `s` is in S, A' read a tuple
`p' = (s, r')` and its edge `e' = (r', k')` with gates `g'`. The derivation
`d' = (p', e', g', f)` has the same head as `d` (the head and F read only `s` and
k). Its last fact arrives at J' >= i'.

- J' > i': `p'`, `e'`, `g'` arrived by i', so the new fact is in `f`, and `d'`
  is enumerated by an F version, which never skips.
- J' = i': the version of the last delta atom of `d'` enumerates it. If that is
  A's version v', all of `d'` is visible to A', so A' derived it. It cannot be
  the other of P/E: that atom would come after v' and hold a delta fact, which
  v' excludes, but A' read it. Otherwise it is an F version.

So `head(d)` is in the result in every case, and the fixpoint is the same.

## Set ids

A skip needs "the same set was already pushed into this key". Sets get ids,
and claims are (key, set id) pairs. There are two ways to get ids.

### Fingerprint mode (default)

- A row's two lanes: two independent 64-bit mixers (splitmix64 and
  MurmurHash3's fmix64), each chained over the row's payload values.
- A set's fingerprint: per lane the wrapping sum of its rows' lane values,
  plus the number of rows. The id is (lane 1 xor a mix of the size, lane 2),
  128 bits. Sums do not depend on order, so nothing is sorted, and nothing
  is stored per set.
- Full payload sets (edge-delta versions) of a plain B-tree payload relation,
  looked up by exactly the route columns: a fingerprint table
  (`souffle::batchskip::FpTable`) maps route -> (fingerprint, size). An entry
  is made on the first miss of its route, by one scan of the set, and is
  then kept up to date: at the top of each loop iteration, before any query
  reads the relation, every tuple of the payload relation's delta is added
  to its route's entry (if the route has one). The activation reads the
  entry instead of scanning, sorting and hashing the set. Payload-delta
  groups are summed from the sorted delta. Sets of set-layout relations keep
  their frozen set ids (see below).
- The generator uses a table only when the loop changes the payload
  relation by the semi-naive merge of `@new` (with the swap of `@delta` and
  `@new`) or not at all. Otherwise, or with another representation, or when
  the lookup binds other columns, sets are summed by a scan on each route
  cache miss.
- While a rule does not skip, its table is dropped at the top of the next
  iteration (it would not be kept up to date); it refills on the next probe.

Exactness:

1. Same source. Within one fixpoint the full payload relation only grows,
   so for one route, a set of a given size is one set: (route, size)
   identifies it exactly. The table entry equals the set: it starts as a
   scan of the set while the relation does not change (queries insert into
   `@new`), and each later tuple of the relation passes once through a delta
   (a delta holds only tuples that were not in the relation: the head check
   of semi-naive evaluation), and is added once. Two activations of one
   route with equal size therefore get equal ids, with no hashing of rows
   involved. A payload-delta group is the delta of one route in one query;
   it is computed once per group.
2. Cross source (different routes, or a delta group and a full set). Equal
   sets always get equal ids. Unequal sets get equal ids only on a
   fingerprint collision, and then a skip can be wrong: the skipped push
   would have derived tuples that the earlier push did not.

Collision bound (a probability statement, not a proof). Model the two lanes
of distinct rows as independent uniform 64-bit values. For two unequal sets
S and T, some row is in exactly one of them; its lane value enters the
difference of the two sums with coefficient +1 or -1, independent of all
other terms, so each lane sum matches with probability 2^-64, and both
together (with the size, which equal ids also need when the sizes are
equal) with probability 2^-128. A wrong skip needs a skipped activation
whose id equals the id of an unequal set claimed under the same key, so over
a run with A activations and C claims the chance of any wrong skip is at
most A x C x 2^-128. For 10^10 activations and 10^10 claims (above the
largest Doop runs measured: eclipse-1cs has 6.5 x 10^8 activations in its
largest rule) that is below 3 x 10^-19. A fingerprint id meets a set-layout
id only if lane 2 equals the fixed tag: 2^-64 per set, and then lane 1 must
also equal a 32-bit set id.

Limits of the model: the mixers are fixed, public functions, not random
ones. Inputs crafted to collide (for example with a generalized birthday
search on the 64-bit lane sums) can break the bound. For programs whose
input facts come from someone who may want a wrong result, use
`SOUFFLE_BATCH_SKIP_FP=0`.

Checking: `SOUFFLE_BATCH_SKIP_FP_AUDIT=1` also computes the exact id of
every set (the intern table below) and keeps, per claim, its exact id and
its source (route, kind, size). With `SOUFFLE_BATCH_SKIP_STATS=1` it prints
per rule how many skips were decided by the same source and how many across
sources, how many had equal fingerprints but unequal sets (`false`, must be
0) and how many table entries differed from a fresh scan (`table_bad`, must
be 0). Audit runs bypass the route cache and are slow.

Relation to `SOUFFLE_BATCH_SKIP_EXACT=0` (old hash-only mode): both trust a
128-bit hash across sources with the same kind of bound. EXACT=0 still
gathered and sorted each set and hashed it in order; the fingerprint mode
does not gather or sort, gets full sets from the table, and needs no hashing
at all to identify a same-source repeat.

Measured (Doop, 16 threads, ursa, Dec 2026; full table in the fpskip work
notes): skip decisions are identical to the exact mode (same activations,
hits and skipped matches per rule). Audit runs on avrora, pmd, sunflow,
spring-2objH, h2-1cs and eclipse-1cs: 2.71 x 10^9 skips, of which 18,232
were same-source and the rest cross-source; 0 false matches, 0 bad table
entries. So nearly every skip rests on the fingerprint, not on the exact
same-source identity. Set-id time (thread sums, profiling build) falls by
about three quarters (avrora 3.64 -> 0.93 s, pmd 4.78 -> 1.36 s, h2-1cs
12.72 -> 3.09 s), but claim time is 5-40 times larger (17-123 s) and is
unchanged, so wall time moves within noise (within +-1% median of 6 reps).
Stored sets (28-269 MB) are replaced by tables of 9-26 MB; peak RSS falls
0.4-2.8%, because the claim tables dominate batch-skip memory.

### Exact intern table (`SOUFFLE_BATCH_SKIP_FP=0`, the old behaviour)

Sets are compared exactly:

- A set is collected in canonical (sorted) order and hashed with two 64-bit
  lanes.
- The intern table stores the rows of every distinct set. On a hash match the
  rows are compared; a mismatch is counted as a collision and does not match.
- Equal set ids therefore mean equal sets.

Cost: a gather and a sort per set (per route cache miss), one pass over the
set to hash it, one compare on a hit, and the rows of each distinct set.
With every rule skipping, stored sets take 101 MB on Doop sunflow 1-obj and
110 MB on spring, with no collisions.

`SOUFFLE_BATCH_SKIP_FP=0 SOUFFLE_BATCH_SKIP_EXACT=0` uses the 128-bit hash
alone (no rows kept, no compare). The exact mode counts collisions, so it
doubles as the check of the hash-only mode.

## Run-time behaviour (`souffle/datastructure/BatchSkip.h`)

- One state object per qualifying rule, a member of the stratum class. It is
  reset before the loop and freed after it.
- Claims: a per-thread cache of recent claims, a read-only table of the claims
  of finished queries, probed without locks, plus a table for the running
  query (1024 shards, spin lock, open addressing). A claim first probes its
  running-query shard without the lock (a version count, odd while a writer
  changes the shard, must be even and unchanged around the probe; arrays
  replaced by a growth are kept to the end of the query), so a pair claimed
  earlier in the query by another thread is found without writing the shard's
  cache line; only a pair not found takes the lock. After each query the
  running table moves into the read-only one. Counters are per thread and
  merged after each parallel loop (`SOUFFLE_BATCH_SKIP_STATS=1` prints how
  claims were answered: local, frozen, unlocked or locked).
- E-delta version: the plain loop over the edge delta. Per edge, the set of its
  route is built from P's index range (with a per-thread route cache), then
  claimed; a skipped edge runs nothing.
- P-delta version, in one parallel region: scatter the delta into buckets by a
  hash of the route; per bucket, sort by route and payload, split into route
  groups and count each group's edges; cut the groups into work items of about
  equal weight (rows x edges, a heavy group is split by edge ranges); run the
  work items.
- Adaptive policy (`Rule::endQuery`, once per query of the rule):
  - Verdicts need `SOUFFLE_BATCH_SKIP_MIN_ACTS` activations (default 20000).
  - Never-fires stop: a rule that skips under `SOUFFLE_BATCH_SKIP_EXIT_HIT` of
    its matches (default 10%) in the current probe window (since it last
    switched on) stops. Checked after each query (see the hysteresis
    below), once the window has
    `SOUFFLE_BATCH_SKIP_MIN_ACTS` activations. The stop
    is a back-off like the one below: tables are kept and the rule re-probes
    later with a fresh window. `SOUFFLE_BATCH_SKIP_EXIT=final` restores the
    old one-shot exit (judged on the whole run so far, also after
    `SOUFFLE_BATCH_SKIP_MIN_QUERIES` queries (32) with a tenth of the
    activation minimum; off for good, tables freed).
  - All verdicts are taken between queries, on the counts of whole queries.
    Those counts do not depend on the thread schedule: in a query every
    distinct set is claimed once and every other activation with that set is
    skipped, whatever the order. A check inside a query does depend on it:
    early in a query few sets are claimed yet, so the share skipped so far is
    lower than the final share. On Doop eclipse-1cs (16 threads) such a check
    stopped the main points-to rule in about half of the runs and cost 14%
    more CPU. `SOUFFLE_BATCH_SKIP_IN_QUERY=1`
    restores the in-query check.
  - Hysteresis: the never-fires verdict (and the zero-hit one below) must hold
    at `SOUFFLE_BATCH_SKIP_EXIT_CONFIRM` consecutive query ends (default 2,
    counting queries with activations), so one query is never judged alone.
  - Zero-hit stop: a probe window with `SOUFFLE_BATCH_SKIP_ZERO_ACTS`
    activations (default 1000) and not one skipped match stops the same way,
    without waiting for `SOUFFLE_BATCH_SKIP_MIN_ACTS`. A rule that skips 10% of
    its matches would almost surely skip one in 1000 activations, so the
    verdict is as safe as the 20000-activation one. It matters for programs
    with many small rules (each with a few thousand activations in all): they
    otherwise pay the skipping form for their whole run.
  - While skipping, the rule is judged on its recent share of skipped matches
    (sums decayed by `SOUFFLE_BATCH_SKIP_DECAY` per query, default 0.9, so
    large queries weigh most). After `SOUFFLE_BATCH_SKIP_PROBE` skipping
    queries (8), a recent share under `SOUFFLE_BATCH_SKIP_MIN_HIT` (0.5) turns
    it off.
  - While off, it runs the plain code and tries again after
    `SOUFFLE_BATCH_SKIP_REPROBE` queries (32); each failed try doubles the
    wait (up to 1024). Tables are kept while off, so a try still finds the
    claims of earlier skipping periods.
  - Before a verdict, a payload-delta query with more than
    `SOUFFLE_BATCH_SKIP_FIRST_MAX_ROWS` outer tuples (100000) runs plain. Such
    a query groups its whole delta before the first claim, so a rule that never
    skips would pay that before the in-query check can stop it. Edge-delta
    queries keep the plain loop order and may always skip.

Why a recent share: hit rates rise during a run as the tables fill. On the
heavy analyses the top rules skip 35-50% of their matches in the first 20000
activations but 78-87% over the run, and they save up to 40% of the run time.
Judging the first activations once switched them off; the recent share lets
them come back. At 16 threads a rule that skips under about half of its
matches is still slower than the plain code (the saved matches are cheap,
while every activation costs a claim and every payload-delta query costs the
grouping), hence the 0.5 threshold.

## Combined with set layout (branch `bs-sl`)

On this branch batch skip also runs on programs with set-layout relations
(docs/set-layout.md). The two features meet in one place: the payload set of an
edge-delta version, read from the full payload relation.

- If that relation has set layout and its keys are exactly the route columns
  (no other column bound by the lookup), a frozen key's set id identifies the
  payload set. Frozen sets are deduplicated by content and set ids are never
  reused while the relation lives, so equal ids mean equal sets. The set id
  replaces collecting, sorting and hashing the rows.
- Young keys (no set id yet), payload-delta versions (the delta is a B-tree) and
  relations without set layout use the fingerprint path as before.
- Set ids and intern ids never match each other (`SetRef::b` carries a tag). A
  set seen once through each path is claimed twice; that costs work, not
  correctness.
- Statistics: `layout_ids` counts payload sets identified by a set id.

### Measurements

16 threads on cpus 32-47 (`numactl -m 0`), 32 threads on 32-63; median of 3,
four builds interleaved. Plain is the `combined` branch binary; set layout only
is this branch with `--no-batch-skip`; batch skip only is this branch on the
program without set-layout qualifiers. Set-layout builds mark the five
relations of the heavy sweep (`VarPointsTo`, `OptArgVarPointsTo`,
`OptRetVarPointsTo`, `InstanceFieldPointsTo`, `ArrayIndexPointsTo`). Wall time in
seconds (change against plain) / peak RSS in GB. Every run's 28 outputs equal
the reference (3/3 in every cell).

| case | threads | plain | set layout only | batch skip only | both |
|---|---|---|---|---|---|
| spring-2objH | 16 | 212.9 / 28.3 | 145.7 (-32%) / 16.1 | 124.3 (-42%) / 28.2 | 125.5 (-41%) / 15.8 |
| eclipse-1cs | 16 | 285.0 / 83.6 | 223.3 (-22%) / 41.3 | 217.6 (-24%) / 84.4 | 206.1 (-28%) / 42.8 |
| h2-1cs | 16 | 174.2 / 49.5 | 136.8 (-21%) / 31.9 | 119.1 (-32%) / 49.0 | 118.7 (-32%) / 32.3 |
| eclipse-2typeH | 16 | 341.3 / 117.8 | 287.0 (-16%) / 42.7 | 254.1 (-26%) / 117.8 | 254.2 (-26%) / 47.2 |
| spring-2typeH | 16 | 47.3 / 15.4 | 38.6 (-18%) / 7.7 | 35.5 (-25%) / 15.6 | 35.3 (-26%) / 8.2 |
| sunflow-2objH | 16 | 22.9 / 6.0 | 20.5 (-11%) / 5.3 | 19.6 (-15%) / 6.0 | 19.8 (-13%) / 5.0 |
| sunflow 1-obj | 16 | 14.6 / 5.6 | 13.8 (-6%) / 4.0 | 14.3 (-2%) / 5.8 | 13.9 (-5%) / 4.1 |
| spring CI | 16 | 16.5 / 7.6 | 16.5 (0%) / 5.3 | 16.8 (+2%) / 7.7 | 17.2 (+4%) / 5.2 |
| spring-2objH | 32 | 167.4 / 28.3 | - | - | 88.6 (-47%) / 16.2 |
| eclipse-1cs | 32 | 241.7 / 85.4 | - | - | 165.7 (-32%) / 44.2 |

- Time: both together run about as fast as batch skip alone; only eclipse-1cs
  gains from both (-28% against -24% and -22%). A likely reason, not measured:
  the two features save overlapping work, the repeated pushes of the same sets.
- Memory: both together keep set layout's saving (35% to 60% on the heavy
  cases), a few points less than set layout alone because of the claim tables.
- Set ids are used only in edge-delta versions; the largest rules run most of
  their activations in payload-delta versions, whose delta is a B-tree. On
  eclipse-1cs the largest rule (648M activations) never uses one.
- spring CI is 4% slower with both; each feature alone is within 2%.
- The 32-thread runs (cpus 32-63) overlapped another job's runs on cpus 48-63,
  so treat those two rows as indicative only.

## Profiling build

Compile the generated program with `-DSOUFFLE_BATCH_SKIP_PROFILE` and run it
with `SOUFFLE_BATCH_SKIP_STATS=1`. Per rule it prints the wall time of its
skipping and plain queries, the grouping time, per shape the parallel region
time and its imbalance (slowest thread minus mean), and per-thread sums of
claim time, lock wait and intern time (the time to get set ids: gathering or
scanning the set, the table lookup, sorting and the intern table; before the
fingerprint mode it covered only the sort, hash and intern lookup).

## Switches

| switch | effect |
|---|---|
| `--no-batch-skip` (souffle, when compiling) | no batch-skip code |
| `SOUFFLE_BATCH_SKIP=off` (run time) | plain code for every rule |
| `SOUFFLE_BATCH_SKIP_FP=0` (run time) | exact intern table instead of fingerprints (old behaviour) |
| `SOUFFLE_BATCH_SKIP_FP_AUDIT=1` (run time) | fingerprint mode, plus exact ids to classify and check every skip (slow) |
| `SOUFFLE_BATCH_SKIP_EXACT=0` (run time, with `FP=0`) | hash-only set ids |
| `SOUFFLE_BATCH_SKIP_NO_FP_TABLE=1` (souffle, when compiling) | no fingerprint tables (full sets are summed by a scan on each route cache miss) |
| `SOUFFLE_BATCH_SKIP_MIN_HIT`, `_DECAY`, `_PROBE`, `_REPROBE`, `_MIN_ACTS`, `_MIN_QUERIES`, `_EXIT_HIT`, `_FIRST_MAX_ROWS` (run time) | adaptive policy, see above |
| `SOUFFLE_BATCH_SKIP_EXIT=final` (run time) | old never-fires exit: off for good, tables freed |
| `SOUFFLE_BATCH_SKIP_ZERO_ACTS` (run time, default 1000, 0 = off) | zero-hit stop: a probe window with this many activations and no skipped match stops at once (back-off), without waiting for `_MIN_ACTS` |
| `SOUFFLE_BATCH_SKIP_IN_QUERY=1` (run time) | old never-fires check inside queries (depends on the thread schedule) |
| `SOUFFLE_BATCH_SKIP_EXIT_CONFIRM` (run time, default 2) | consecutive query ends the never-fires verdict must hold |
| `SOUFFLE_BATCH_SKIP_STATS=1` (run time) | per-rule counters on stderr |
| `SOUFFLE_BATCH_SKIP_TRACE=1` (run time) | one line per query of each rule on stderr: activations, matches, skips, state, reason of a switch |
| `SOUFFLE_BATCH_SKIP_REPORT=1` (souffle, when compiling) | which rule versions qualify, and why not |

The interpreter does not do batch skip.
