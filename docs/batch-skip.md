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

## Exactness of "equal set"

Sets are compared exactly:

- A set is collected in canonical (sorted) order and hashed with two 64-bit
  lanes.
- The intern table stores the rows of every distinct set. On a hash match the
  rows are compared; a mismatch is counted as a collision and does not match.
- Equal set ids therefore mean equal sets.

Cost: one pass over the set to hash it, one compare on a hit, and the rows of
each distinct set. Stored sets of all rules: 101 MB on Doop sunflow 1-obj and
110 MB on spring; no collisions. With the target tables (5.2 and 4.7 million
keys), peak memory grows by about 0.5 to 0.8 GB at 16 threads.

`SOUFFLE_BATCH_SKIP_EXACT=0` uses the 128-bit hash alone (no rows kept, no
compare). The exact mode counts collisions, so it doubles as the check of the
hash-only mode.

## Run-time behaviour (`souffle/datastructure/BatchSkip.h`)

- One state object per qualifying rule, a member of the stratum class. It is
  reset before the loop and freed after it.
- Target table and intern table are sharded hash tables with one mutex per
  shard. Counters are per thread and merged after each parallel loop.
- E-delta version: per edge, the set of its route is built from P's index
  range, with a per-thread route cache for the current query.
- P-delta version: the delta of P is copied, sorted by route and payload, and
  split into route groups (large copies are sorted with the GNU parallel
  sort); the groups run in parallel, each group looks up its
  edges in E and hashes its set when the first edge passes the gates.
- Adaptive switch: after `SOUFFLE_BATCH_SKIP_MIN_ACTS` activations (default
  200000), a rule whose hit rate is below `SOUFFLE_BATCH_SKIP_MIN_HIT` (default
  0.05) stops skipping, frees its tables and runs the plain code.

## Switches

| switch | effect |
|---|---|
| `--no-batch-skip` (souffle, when compiling) | no batch-skip code |
| `SOUFFLE_BATCH_SKIP=off` (run time) | plain code for every rule |
| `SOUFFLE_BATCH_SKIP_EXACT=0` (run time) | hash-only set ids |
| `SOUFFLE_BATCH_SKIP_MIN_ACTS=n`, `SOUFFLE_BATCH_SKIP_MIN_HIT=f` (run time) | adaptive switch |
| `SOUFFLE_BATCH_SKIP_STATS=1` (run time) | per-rule counters on stderr |
| `SOUFFLE_BATCH_SKIP_REPORT=1` (souffle, when compiling) | which rule versions qualify, and why not |

The interpreter does not do batch skip.
