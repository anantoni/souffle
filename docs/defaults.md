# Defaults of this fork (release1)

Everything that was measured as a win is on by default. Each feature keeps an off-switch.
Plain `souffle -jN -o prog program.dl` gives the configuration all our adopted numbers were
measured with (it used to need `--parallel-merge --autoplan` when compiling and
`--io-jobs=N` when running).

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

`--auto-setlayout`, `--probe-memo`, `--adaptive-join`, `--autoplan-userplans`,
`SOUFFLE_IO_INSERT=parallel`, `SOUFFLE_BATCH_SKIP_IN_QUERY=1`.
