# release19 (19 Dec 2026)

Base: release18 (a8a9ef79b). Commit 3800a8740.

## Changes
- busythreads (eca2b41d5): live busy-threads line. Knob SOUFFLE_LIVE_THREADS_MS (default 1000 ms; 0 = off).
- idle1 (bca1e3f37): bulk-insert fix. Kafka ci-nout 64T wall 89.5/90.5 s -> 82.2/82.3 s (-8.5%).
- apgap3 (21925d9a4): autoplan ap2 (sticky F after 4 wins), ap3 (small-delta F cost), ap4 (catch-up probe when the delta grows >4x past the largest one probed). Fixes the site-119 lock-in: forced repro 768-805 s -> 562-588 s CPU; spring 2objH noplan j16 median 560.7 s vs hand plans 563.6 s.

## Checks
- ctest 3947/3947, io1 and default.
- Gigahorse: 92 contracts x2, 0 count/content diffs, 0 missing.
- FlowLog suite: 27/27 sizes equal.
- Doop hashes equal to release18: spring 2715cd337873d1c4/28, kafka 6848c9d177bd1415/30.
- Compile time unchanged (A-2objH 62.6 vs 63.3 s).
- Spring 64T: 24.6 vs 24.3 s (noise); spring 16T: same.
