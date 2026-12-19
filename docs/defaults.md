# Defaults of this fork (release1 to release23)

Everything that was measured as a win is on by default. Each feature keeps an off-switch.
Plain `souffle -jN -o prog program.dl` gives the configuration all our adopted numbers were
measured with (it used to need `--parallel-merge --autoplan` when compiling and
`--io-jobs=N` when running).

## Changed in release23

| feature | default | off-switch |
|---|---|---|
| automatic set layout, adaptive choice (docs/set-layout.md, "Adaptive choice"), compiled programs: candidate relations whose B-tree needs two or more index orders start as B-trees and switch to set layout at run time past `SOUFFLE_SETLAYOUT_SWITCH_GB` | on | `--no-auto-setlayout` (or `.pragma "no-auto-setlayout" ""`); run time `SOUFFLE_SETLAYOUT_SWITCH_GB=off` keeps every relation a B-tree |

`--auto-setlayout` is still accepted. The default choice prints nothing; `--auto-setlayout` given
explicitly (option or pragma), `--auto-setlayout-static`, or `SOUFFLE_AUTO_SETLAYOUT_DEBUG` print
the chosen relations and keys on stderr as before. Measured on Doop kafka C-ci-nout: 16T -17%
wall, 64T -13%, peak 204 -> 141 GB; spring, eclipse, lucene, xalan within 2% (same-branch pairs,
section "Adaptive choice: cheaper rounds" of docs/set-layout.md).

## Changed in release4

| feature | default | off-switch |
|---|---|---|
| split output for `-o` / `-c`: large rules, rule-group setups and stratum tasks go to extra source files, bundled into N translation units under `<binary>.src/` | on for programs with at least 400 queries; `SOUFFLE_SPLIT=1` forces it for any program | `SOUFFLE_SPLIT=0` (one source file, as before) |
| number of translation units of split output | `SOUFFLE_SPLIT_UNITS=N`, else min(16, CPUs `souffle` may run on) | `SOUFFLE_SPLIT_UNITS=1` |
| parallel compile of several sources in `souffle-compile.py` (split output, or `-G`/`-C` sources) | `SOUFFLE_COMPILE_JOBS=N`, else min(16, CPUs it may run on), at most one job per source | `SOUFFLE_COMPILE_JOBS=1` |

With LTO on (the default) each unit is compiled to an LTO object in parallel and the link runs
the code generation in `-flto=N` partitions.

The allocator is now part of the install: configure with
`-DSOUFFLE_MALLOC_LIBRARY=/path/to/libmimalloc.so.2` (a shared or static allocator build) and
`cmake --install` places it in `<prefix>/lib/souffle-malloc/` with its soname link, the
`libsouffle-malloc.so` link that `souffle-compile.py` looks for, and its licence
(`SOUFFLE_MALLOC_LICENSE`, else a `LICENSE` next to the library or one directory up). Without
that option nothing is installed there and compiled programs use the system malloc.

## Changed in release1

| feature | default | off-switch |
|---|---|---|
| measured plan choice (docs/autoplan.md), compiled programs | on | `--no-autoplan`; run time `SOUFFLE_AUTOPLAN=0` |
| parallel merge of new tuples into full relations | on | `--no-parallel-merge` |
| IO threads (docs/parallel-io.md) | `--io-jobs`, else `SOUFFLE_IO_JOBS`, else the number of evaluation threads (`-j`) | `--io-jobs=1` or `SOUFFLE_IO_JOBS=1` |
| replacement allocator, installed compiler only | `souffle-compile.py` links `<prefix>/lib/souffle-malloc/libsouffle-malloc.so` (or `.a`) when that file exists and `SOUFFLE_MALLOC` is unset | `SOUFFLE_MALLOC=none` |
| link-time optimisation of compiled programs (GCC, release builds) | `souffle-compile.py` adds `-flto=N -flto-partition=balanced`, N = min(16, CPUs it may run on) or `SOUFFLE_LTO=N` | `SOUFFLE_LTO=0` |
| user `.plan` orders | followed exactly, with or without `--autoplan` | `--autoplan-userplans` |

`--autoplan` and `--parallel-merge` are still accepted (they change nothing). Giving a feature
and its `--no-` switch together is an error. The defaults are defaults, not explicit settings,
so a `.pragma` or `-P` can still set `autoplan` (for example `"flip"` in tests).

The interpreter: `--parallel-merge`, the IO default and the user-plan rule apply; `--autoplan`
has no effect there (the interpreter keeps the static size test).

With `-j1` nothing changes for IO (one IO job, as before).

## Already on before release1

Delta-first plans (`--delta-first=0` off), partitioned merges (`--no-partitioned-merge`),
insert buffers (`--no-insert-buffers`), query buffers (`--no-query-buffers`), head checks
(`--no-head-check`), batch skip (`--no-batch-skip`, `SOUFFLE_BATCH_SKIP=off`), concurrent rules
(`--no-concurrent-rules`), batch-skip groups (`--no-batch-skip-groups`), bulk groups
(`--no-bulk-groups`), streamed outputs (`--no-stream-outputs`, `SOUFFLE_STREAM_OUTPUT=0`), split
loops (`--no-split-loops`), exit-purge skip (`--no-skip-exit-purge`), thread placement
(`SOUFFLE_THREAD_PLACEMENT=off`), and the IO and bulk-insert details listed in
docs/parallel-io.md and docs/parallel-eval.md.

## Off by default (experimental)

`--auto-setlayout-static`, `--probe-memo`, `--adaptive-join`, `--autoplan-userplans`,
`SOUFFLE_IO_INSERT=parallel`, `SOUFFLE_BATCH_SKIP_IN_QUERY=1`.
