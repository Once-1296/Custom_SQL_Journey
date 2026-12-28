# Profiling MapSQL

The tools behind the v3 bottleneck report: a driver that runs one workload in a loop, scripts
around `perf`, Cachegrind instruction counts that CI checks, and a comparison of benchmark runs.
[Profiling](../../docs/internals/profiling.md) in the docs explains how to read what they print.

| Tool | What it does |
|---|---|
| `tests/bench/profile.cpp` (`mapsql_profile`) | Loads the master benchmark's sales table once, then loops one workload: `pk`, `index`, `range`, `update`, `group`, `filter`, `window`, `scan`, `prepare`, `load`, `batchload`, `insert1`. MapSQL in any layout, or SQLite. |
| `record.sh` | `perf record` of the measured loop only: user-space cycles on one performance core, frame-pointer call stacks. |
| `fold.py` | Self time by subsystem, the top functions, folded stacks for flame graphs. |
| `stat.sh` | Instructions, cycles, branch and cache misses of the measured loop. |
| `count_syscalls.c` | An `LD_PRELOAD` library that counts pread, pwrite, syncs, fcntl and fstat. |
| `instructions.py` | Instructions per operation under Cachegrind; CI fails when one rises by more than 3%. With `--allocations`, heap allocations per operation under DHAT instead. |
| `alloc_sites.py` | Where one operation allocates: DHAT's sites for N iterations minus none, by MapSQL file and line (use the prof build). |
| `bench_stages.sh` | Several builds' `mapsql_bench`, interleaved, for a fair comparison of versions. |
| `ci14/run.sh` | CI's instruction counts (Ubuntu 24.04, GCC 14) reproduced in Docker, and where two builds' counts differ. |
| `compare.py` | Two `mapsql_bench --json` runs side by side, and against SQLite. |

## Builds

```sh
cmake --preset prof && cmake --build --preset prof      # frame pointers and symbols, for perf
cmake --preset release && cmake --build --preset release # what instructions.py counts
cmake --preset bench && cmake --build --preset bench     # mapsql_bench with DuckDB and PostgreSQL
```

The `bench` preset needs DuckDB's library (`pacman -S duckdb`, or any `libduckdb` with `duckdb.h`)
and PostgreSQL's (`libpq`, plus `initdb` and `pg_ctl` on `PATH`).

## A profile

```sh
tools/perf/record.sh pk.data build/prof/tests/mapsql_profile --workload pk --dir /some/disk
tools/perf/fold.py pk.data --folded pk.folded       # then any flame graph tool
tools/perf/stat.sh build/prof/tests/mapsql_profile --workload pk --dir /some/disk
tools/perf/record.sh sqlite-pk.data build/prof/tests/mapsql_profile --engine sqlite --workload pk
```

`--dir` must be on a real disk: on tmpfs, syncs cost nothing. The first run of a workload loads
its table (a million rows by default, `--rows` to change); later runs reuse it. `--fresh` loads
it again and keeps the loading process, which is what a program that loads and then queries sees.

`perf_event_paranoid` at 2 (the usual default) allows user-space sampling only, so the scripts ask
for `:u` events, and `--user-callchains`. Kernel time comes from the `usage:` line the driver prints
(getrusage), and syscall counts from `count_syscalls.c`:

```sh
cc -O2 -shared -fPIC tools/perf/count_syscalls.c -o count_syscalls.so -ldl
LD_PRELOAD=./count_syscalls.so build/release/tests/mapsql_profile --workload scan
```

## Instruction counts

```sh
tools/perf/instructions.py --profile build/release/tests/mapsql_profile --check tests/bench/instructions.json
tools/perf/instructions.py --profile build/release/tests/mapsql_profile --update tests/bench/instructions.json
```

Each workload runs twice under Cachegrind, with no iterations and with N, and the difference over
N is one operation's instructions. The count repeats exactly from run to run, so a change of a
few percent is real. It differs between compilers, so `tests/bench/instructions.json` keeps one
set per compiler (`mapsql_profile --version`). After a change that lowers the counts, run
`--update` with both the local compiler and CI's (the CI job prints its numbers).

## Before a push

```sh
build/bench/tests/mapsql_bench --scales 100000,1000000 --dir /some/disk --json after.json
tools/perf/compare.py before.json after.json --gate
```
