# release20 (19 Dec 2026)

Base: release19 (1ae528d54). HEAD a6f978c8f = release19 + team1 444e608de + onethread b581add6c.

## Changes
- team1: WriteStream uses roundTeam (team switches 400 -> 20); ParGate runs small-outer loops (<32 tuples) on one thread unless measured worth a team. Knobs SOUFFLE_PAR_SMALL_OUTER (0=off), SOUFFLE_PAR_SMALL_NS.
- onethread: a team of 1 takes the sorted bulk insert path (was per-tuple with locks); CSV stores without an IO pool write 64k-row blocks with the fast formatter on the same thread.

## Results (installed builds, node 1)
- spring 2objH 64T wall median: r19 24.20 s -> r20 23.55 s.
- kafka ci-nout 64T: unchanged (~83-84 s).
- j1 CPU: spring 549 -> 433 s; lucene 296 -> 223 s; kafka ci 3671 -> 2192 s (onethread screen). Kafka j1 peak RSS 233 -> 281 GB.

## Checks
- ctest 3947/3947, io1 and default.
- Gigahorse 92 contracts, 0 count/content diffs, 0 missing.
- FlowLog suite 27/27 sizes equal.
- Hashes: spring 2715cd337873d1c4/28, kafka 6848c9d177bd1415/30, lucene 8fa44185c327c5b7/28.
