# Automatic join plans (`--autoplan`)

Branch `autoplan`, off `memfix` c0b1a1c25. Compiled programs only. On by default since release1
(`--no-autoplan` turns it off; see docs/defaults.md); when off the generated code is the same as
before (byte for byte, checked).

## Problem

A semi-naive rule version reads one delta relation D. Its join order is fixed when the program
is compiled. With `--delta-first=N` (default 64) a version whose delta is not the outermost loop
gets a second, delta-first plan; at run time the delta-first plan runs when |D| <= N and the
static plan otherwise. One threshold does not fit all programs:

| case | delta-first at <= 64 tuples | delta-first always |
|---|---|---|
| FlowLog bipartite roadNet-CA (compute) | 9.0 s | 1.0 s |
| FlowLog sg G10K (compute) | 43 s | 59 s |

Earlier, size-ratio rules (`--adaptive-plan`, 6 Dec) lost 30% on spring at 16 threads. A size
ratio is not a cost: the same delta size costs very different time in different plans.

## What is chosen

Per semi-naive rule version that has a delta-first variant, per round: plan **S** (the static
plan: SIPS or user `.plan` order) or plan **F** (delta-first: D outermost, rest by max-bound
SIPS).

Candidates use existing indexes only. The candidate set is exactly the pair memfix already
compiles: memfix builds the F plan for every such version, so index selection already has F's
searches. `--autoplan` changes only the run-time test that picks between the two plans; the
index set is identical to memfix (checked: same relation types in the generated code). No new
index is ever created, so there is no per-insert cost to weigh.

Other orders (a third atom first, other inner orders) are not candidates: each would need its
own searches and could add or widen indexes. They need the separate gain-vs-index-cost test and
are left out.

## Cost measure

The cost of a plan in a round is the thread time spent in the body of its parallel outer loop
(souffle::SplittingLoop), summed over all threads. Each loop range already reads the clock to
decide on splitting; the chooser adds two clock reads per range (not per tuple). Range times
are summed in locals and published to the shared counters once per thread visit of the loop, so
there are no shared writes per range. (A first version did two atomic adds and a CAS per range;
timing every visit as one block instead was tried and dropped: its noise made good overrides
fail on FlowLog roadNet, 1.05 s -> 5 s.) Idle and spinning time is not counted, so a rule's cost
is not inflated by other rules of the same rule group.

Because thread time ignores parallelism, a plan whose work sits in one range (say a one-tuple
delta whose join fans out) would look cheap while it holds up the round. So the cost of a round is

    cost = max(thread time, longest single range x team size)

That is the team time the rule occupies.

Batch-skip forms run their own parallel regions, not a SplittingLoop. Their wall time is recorded
and counted for the whole team (cost = wall x team), both inside rule groups (the "alone" path)
and outside. Without this, the delta-first plan of Doop's heaviest site was never measured.
Plans whose outer loop is not parallel at all record nothing. A plan without data is never chosen
over the static rule (below), so such versions keep the memfix behaviour.

Only the loops of rules with a chooser site are timed: they are emitted as
`SplittingLoop<Chunk, true>`; every other loop is `SplittingLoop<Chunk>` and compiles with no
timing code at all (the timing branch is `if constexpr`). The clock is read through one
out-of-line function, and the per-range wrapper is forced inline, so a timed loop's body is
inlined exactly as an untimed one. (Before this, every loop of the program carried the timing
code; on Doop that was +1.4 MB of text and about +1% run time even with timing switched off.)
In `SOUFFLE_AUTOPLAN=0` and `=alt` nothing is timed.

A variant that skipped timing on "settled" sites (re-checked every 2^k rounds, ap7) was dropped:
an untimed plan's model is frozen, so a site that settled on S early (F predicted from a few
tiny-delta rounds, pessimistic) never saw S grow, and FlowLog roadNet locked onto S on 2 of 4
sites in some runs (1.1 s -> 3-6 s). Timing costs too little to be worth that risk.

## Model

For each plan p of each version, a linear model of cost in the delta size d = |D|:

    cost_p(d) = a_p + b_p * d

fitted by least squares with exponential forgetting (weight 0.8 per new sample), so drift (a
growing full relation in the outer loop of S) is followed within a few rounds. With one distinct
d value only: S is taken as constant (a = mean cost; the outer scan dominates S), F as
proportional (b = cost/d). A negative a falls back to proportional; a negative b (cost not
growing with d, i.e. noise) falls back to the plan's form: constant for S, proportional for F.
For S these fallbacks lean towards the memfix choice at larger d (they underestimate S).

F must not fall back to a constant: F's cost goes to zero with its delta. (main9 did that: on
FlowLog z3 three costly F rounds at 270k-440k tuples gave a flat F model of 0.2 s thread time,
so at d <= 64 the chooser predicted F at 0.2 s and overrode the default F with S in 614 rounds;
each such S round scans the outer relation. z3 10.2 s -> 6.4-8.0 s with the fix, bs4 8.6 s.)

The size test is O(1) (B-tree element counter), unlike the old `sizeAtMost(D, N)` walk.

## Decision per round

    default = (d <= N) ? F : S          (the memfix rule; N = --delta-first)
    other   = the other plan

1. No data for both plans, or in a cool-down: run `default`.
   Also run `default` when it is predicted to cost under 1 ms x team size (min stakes): such a
   round cannot gain enough to pay for one wrong round, and the cost measured on such short
   loops is mostly noise. On Doop h2-1cs this cut the sites with overrides from ~60 to ~10.
2. Predict both. F's model is trusted only up to G = 4 x the largest d at which F was measured;
   above that, F is predicted pessimistically: up to 64 x that d as a + 2b x d (intercept plus
   twice the slope of F's fit; 2 x proportional without a usable fit), farther as
   2 x (largest cost/d ever seen for F) x d. S's prediction is multiplied by
   max(1, |outer| / |outer| at S's last measured round): S scans its outer relation, and while F
   runs S's model in d alone goes stale as that relation grows.
3. Hysteresis. If the last round ran `default`, switch to `other` only if
   `pred_other * 1.2 < pred_default` and the saving is at least 10 us x team size.
   If the last round ran `other`, stay on it while `pred_other <= pred_default`.

So the chooser starts from the memfix choice and leaves it only on measured evidence, with a
margin to enter and none to stay (no flapping around the break-even point).

Why not 2 x the worst cost/d for every extrapolation (main9): F is mostly measured at d <= 64,
where a fixed per-round cost dominates (the longest range x team size, the start of a parallel
region). On Doop pmd (all `.plan` removed) CallGraphEdge's F cost ~50 us at d = 2, so above
d = 256 F was predicted ~100x too high and S ran in 333 rounds (6.3 s thread time vs 0.07 s for
F's 158 rounds). Intercept + 2 x slope keeps the fixed cost fixed.

### Only the plan that ran is measured

Loops that time their whole region (batch-skip forms; rule-group loops that run alone) record a
cost even when their plan was not chosen: the empty region costs a few us at any d. main9 folded
those samples into the other plan's model, so on Doop a batch-skip F looked free at d = 10^4
(VarPointsTo via HeapInterproceduralAssign: ~6 us predicted, tens of ms real); the overrides it
caused failed and backed off, and S ran most big rounds (spring: autoplan 32 s on that rule vs
21 s hand). Now only the cost of the plan chosen for the round is folded; the other is dropped.

## Bounded exploration

A plan is predicted only from its own measured rounds, and the memfix default supplies most of
them (F at small deltas, S at large ones). F moves to larger deltas in steps of at most 4x its
largest measured delta, unless even a pessimistic F is clearly cheaper.

Probes. While S is the default but costs under the stakes, no override can happen, so F's
measured range would stay at d <= 64 until S becomes costly, and then F is predicted from far
away. So when d is more than twice both F's largest measured delta and the last probed delta,
d <= 4 x F's largest measured delta, and F is predicted under the stakes (1 ms x team size), F
runs once (a probe). F's measured range thus doubles step by step while it is cheap; at most
log2(max d) probes per site, each under the stakes. A probe is not an override: a worse F is not
a failure and causes no back-off.

One case needs a trial: every delta is above the limit, so F is never measured (FlowLog andersen:
delta-first always is 16x faster, and the chooser without a trial never finds out). A site whose
F has no data runs F once, in a round where

- S has at least one measured round and is predicted to cost at least 1 ms x team size, and
- |D| <= |outer relation of S| / 8, so F starts from at most 1/8 as many tuples as S, and
- |D| <= 1/4 of the largest delta S was measured at (the delta is past its peak), or
  |D| <= |outer relation of S| / 64.

The last condition bounds what a bad trial costs: F's cost follows its delta, so a trial on a
small delta, or on one 64x smaller than what S scans, is cheap even when F is the worse plan.
(FlowLog netflix needs the second form: 16k delta tuples against a 100M-tuple outer relation
while the deltas still grow; F then costs nothing and S 1.3 s thread time per round.) Without it, FlowLog cvc5 tried F at 423k
tuples (round 3, deltas 688k, 721k, 423k, 231k, 303, ...), where F costs 2x S per round; and as
S's two earlier rounds had the same d, S was modelled as constant (15.4 s thread time) while it
really cost 6.5 s at 423k, so the trial looked good and F also ran round 4: cvc5 3.3 s -> 4.3 s.
Sites whose deltas fall fast still get the trial early (andersen: 4M -> 819k in round 2).

The size ratios only decide when the single trial happens; whether F is kept is decided by the
measured costs afterwards. On sg the outer relation of S (Arc) is far smaller than the deltas, so
no trial happens and sg keeps S.

Every override (trial or not) is checked against the default's prediction made at decision time.
If its actual cost exceeds that prediction by more than 20%, the override failed: the version
runs `default` for 2^k rounds (k = number of failures, capped at 1024 rounds). Wrong overrides
thus cost at most one round each, and their number grows only logarithmically with the number of
rounds.

An override also failed when its plan cost more than the default's prediction by any amount and
more than 2x its own prediction: then the chosen plan's model no longer describes it, and the
next round's prediction is no better. FlowLog cspa-httpd, ValueAlias via delta ValueFlow: F's
cost per delta tuple rises from 2 to 119 us over rounds 3-10 as the relations it probes grow,
while d stays near 15k. F at round 9 cost 569 ms, 6x its prediction and 17% above S's prediction
(484 ms, scaled by S's grown outer relation), so it passed the 20% test; round 10 then ran F
again at 1.8 s, predicted 53 ms, against 1.25 s for S. main10 flipped between the two paths from
run to run (round 9 failed or passed by chance: 1.1 or 3.4 s of thread time on that rule); now it
fails, and cspa-httpd takes main10's fast path every time.

### Incumbent default above the limit (apgap1)

Above the limit the memfix default is S. On Doop without `.plan` directives the chooser overrides
S with F on most rounds of the heavy sites, so S is measured only in the early rounds, while its
outer relation is small. When an override then failed, the cool-down ran the default, S, which by
then scanned an outer relation 50x larger than when S was last measured: spring 2objH,
HeapInterproceduralAssign v1 (delta StoreHeapInstanceField), 435 ms per S round where F costs a few
ms; VarPointsTo v1 (delta OptReturnAssign) 14.8 s thread time in S after 6 failures, 4.7 s with F
forced. So a site whose F won 4 overrides in a row above the limit runs F by default there (the
incumbent); it returns to the size rule after a failed F override or after 4 successful S overrides
in a row above the limit. Overrides on spring drop from ~2700 to ~150.

`SOUFFLE_AUTOPLAN_FORCEF=id,id,...` (diagnosis): those sites always run F and are still timed, so
their cost in the report can be compared with the chooser's on the same program (site ids are in
the `SOUFFLE_AUTOPLAN_REPORT=2` output).

## User plans

A rule version with a user `.plan` runs exactly the user's order under `--autoplan`, as stock
Souffle would: no delta-first variant, no chooser site, no size rule. `--autoplan-userplans`
lets the chooser handle such versions like all others (the size rule and the chooser apply to
their two plans).

Since release1 this holds with `--no-autoplan` too: a version with a user `.plan` gets no
delta-first variant unless `--autoplan-userplans` is given (before, without `--autoplan` the
memfix size rule applied to every version, user plans included).

On the Doop programs used here (souffle-plan.dl, 19 `.plan` directives) only one rule has a
planned version that does not start with its delta (MethodHandleCallGraphEdge_Candidate, versions
0 and 1): 110 chooser sites instead of 112 on A-2objH.

## Consistency

The two plans are two queries with complementary conditions (`choose == F` and `choose != F`).
Both conditions call the same site object with the round number of the enclosing loop (a
counter the synthesiser adds to loops that contain chooser sites; the delta relation objects
keep their addresses across rounds, so they cannot tell rounds apart). The first call of a round
folds in the measured cost of the previous round and decides; any later call in the same round
returns the same answer. So the two conditions of one round always agree, also when one of them
is skipped (short-circuit on an empty relation) or when the two plans land in different rule
groups and one has already run (its cost is folded only in the next round). Decisions are made
on the thread that sets up the round, under a per-site mutex.

## Switches

- `--autoplan` (souffle option, on by default): emit chooser sites. Needs `--delta-first` > 0
  (default 64). Ignored by the interpreter (it keeps the static size test).
- `--no-autoplan` (souffle option): no chooser sites; the size rule alone picks the plan.
- `--autoplan-userplans` (souffle option): also give versions with a user `.plan` the delta-first
  variant and, with `--autoplan`, a chooser site (see User plans).
- `SOUFFLE_AUTOPLAN` (run time): unset or `1` = choose; `0` = the memfix rule (d <= N);
  `alt` = delta-first always (for measurements).
- `SOUFFLE_AUTOPLAN_REPORT=3`: as 2, plus one stderr line per decision (`aptrace`) and per measured
  round (`apfold`), for diagnosis.
- `SOUFFLE_AUTOPLAN_REPORT=1`: at exit, per site with any override: rounds per plan, overrides,
  failed overrides, cost per plan, to stderr (`2`: every site).
- `.pragma "autoplan" "flip"`: test mode, the two plans take turns round by round
  (tests/evaluation/autoplan_flip).

## F's model at small deltas (apgap2)

At or below the limit, plan F is predicted from a second cost model fitted only on F's rounds with
|D| <= limit. The fit over all of F's rounds is pulled up by its large-delta rounds (overrides and
incumbent rounds above the limit). On spring 2objH it predicted F at 27 ms for |D| = 16, where F's
rounds there cost a median 0.17 ms, and that made S overrides at small deltas look worth taking.
Screen (spring n=7, lucene n=4, interleaved): failed overrides 16 -> 10 on spring, 27 -> 17 on
lucene; CPU equal to ap2 and to the hand plans within noise; row hashes equal.

## Catch-up probe of F (apgap3)

F is probed while |D| lies in (2x, 4x] of its largest measured delta and F is predicted under the
stakes. When the deltas grow past 4x before such a probe runs, F is predicted pessimistically
from rounds of a few tuples (mostly fixed cost; ~10x its real cost per tuple) and never runs again,
while S's cost grows with its outer relation. On spring 2objH this locked one site into S for 420
rounds (282 s thread time vs 65 s for F; run CPU 801 s instead of ~565 s; 1 in ~30 runs).
A catch-up probe now runs F once when |D| > 4x F's largest measured delta, S is predicted above
the stakes, and |D| <= |outer| / 8 (the test of the first trial of an unmeasured F). The probe
moves F's largest measured delta up, so the next catch-up needs 4x more delta again.

Diagnosis: SOUFFLE_AUTOPLAN_NOWINDOW=id,... lets the windowed probe run only once at those sites,
which reproduces the lock-in on demand (spring site 119: release18 and apgap2 lock in, about
770-805 s CPU; apgap3 recovers, 562-588 s).
