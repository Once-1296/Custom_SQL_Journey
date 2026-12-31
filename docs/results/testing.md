# Testing campaigns

MapSQL is tested by its spec (golden files and sqllogictest files a person reviewed), by about
1,080 unit and integration tests run on five platforms for every push, and by the long campaigns on
this page, run in a release build (and the fuzzers under ASan and UBSan). The 2.0 release had the
first campaign; [3.0's](#the-30-campaign) repeated every kind of run after v3's speed work, which
changed most of the engine's hot paths.

## The test suite, on every push

| Where | What |
|---|---|
| Linux GCC, Linux GCC + ASan + UBSan, Linux Clang + ASan + UBSan, Linux Clang + TSan, macOS Clang, Windows MSVC | the whole suite, about 1,080 tests, warnings as errors |
| Linux GCC without the network code (`MAPSQL_OMIT_NETWORK`) | the suite that applies, about 920 tests |
| Instruction counts (Cachegrind, GCC 14) | 18 workloads; the job fails if one executes 3% more than `tests/bench/instructions.json` says (3.0) |
| `tests/sql/*.test` (18 files) | what statements do, in sqllogictest format, each run under the row, column and PAX layouts |
| `tests/expressions/*.test`, `tests/parser/*.test`, `tests/lexer/*.test` | what expressions compute, how statements parse, how text splits into tokens |
| `tests/capi/capi_test.c` | the C API, four ways: the library and the amalgamation, embedded and through a server |
| the bindings' own tests and `examples/` | Python, JavaScript, Go, Rust and C++, and one program in all six languages printing the same output, embedded and against a server |

## Differential testing against SQLite

A generator makes random schemas, rows and queries (joins, subqueries, aggregates, `CASE`,
`LIKE`, `IN`, set operations, `NULL`s everywhere) in the part of SQL where MapSQL and SQLite
agree, runs each query on both, and compares the rows. Each query also runs on MapSQL with and
without random indexes, and passes a metamorphic check that needs no oracle (ternary logic
partitioning: the rows equal those where a predicate is TRUE, plus NOT, plus NULL).

| Run | Queries | Differences |
|---|---:|---:|
| Part 4 (the query engine's done-when) | 1,000,000 | 0 |
| Part 8 (with and without indexes) | 140,000 | 0 |
| **2.0 campaign**: 360 runs of 50,000, six in parallel, SQLite 3.55.0 | **18,000,000** | **0** |
| 2.0 final round, on the released code: 30 runs of 50,000, seeds 5000 to 5504 | 1,500,000 | 0 |

```bash
MAPSQL_TEST_SEED=1000 MAPSQL_TEST_SCALE=250 build/release/tests/mapsql_unit_tests \
  --gtest_filter='SqliteDifferentialTest.*'          # one run: 50,000 queries
```

## Crash recovery at every I/O point

A workload of eighteen transactions (DDL, indexes, a loop, savepoints, `TRY`, `ALTER TABLE`,
users, a drop, and since Part 12 three `VACUUM`s, one of them rolled back) does 30,160 I/O
operations on the database file and its log (26,456 before the `VACUUM`s). For each one, the
workload runs on a fresh database that loses power at that operation: everything after it fails,
and every sector written since its file's last sync keeps or loses its change at random. A fifth
of the runs lose power again during recovery. Reopening must give exactly the state after the
last commit that returned, or after the one in flight, and the indexes must agree with their
tables.

| Run | Crash points | Failures |
|---|---:|---:|
| Part 9 (the done-when), seed 20261224 | 26,456 | 0 |
| 2.0 campaign, seeds 7 and 8 (other sectors survive) | 52,912 | 0 |
| 2.0 final round, on the released code, seed 9 | 26,477 | 0 |
| Part 12, with `VACUUM` shrinking the file, seed 20261224 | 30,160 | 0 |

```bash
MAPSQL_TEST_SEED=7 MAPSQL_TEST_SCALE=1000 build/release/tests/mapsql_unit_tests \
  --gtest_filter='CrashRecoveryTest.*'               # about six minutes
```

## Model tests

Each storage structure runs long random workloads against a simple reference implementation: the
transactional pager (with savepoints, a tiny cache, random I/O faults and crashes), slotted pages,
the table store, the B+tree and the hash index at every page size, and the equivalence of layouts
and of indexes.

| Run | Result |
|---|---|
| 2.0 campaign: every model and equivalence test, `MAPSQL_TEST_SCALE=100`, seeds 1 to 5 | passed |
| B+tree and hash models after the in-place leaf changes, scale 10, seeds 11 to 16 | passed |
| Final round, on the released code: all thirteen, scale 100, seed 21 | passed |

The pager's model test found two real bugs while Part 9 was built: a truncated log that a crash
could bring back in part, and a checkpoint held back by the committing connection's own snapshot.

## The privilege matrix

Six users (an owner, a reader, a writer, a role member, a stranger with a view grant, a superuser)
by seventeen statements: each cell's outcome, "ok" or the exact error, inside `BEGIN … ROLLBACK`,
both with sessions in one process and through a real server.
`tests/unit/engine/privilege_matrix_test.cpp`; a mutation check (removing the view privilege
check) makes it fail.

## Fuzzing

libFuzzer under ASan and UBSan, 25 minutes each for the 2.0 release:

| Fuzzer | What each input is | Inputs | Problems |
|---|---|---:|---:|
| `mapsql_parser_fuzzer` | SQL text: must parse, rebuild itself byte for byte, render its errors | 1,638,842 | 0 |
| `mapsql_json_fuzzer` | a layout map | 38,345,254 | 0 |
| `mapsql_server_fuzzer` | bytes from a client, through the real handshake and login | 115,647 | 0 |
| `mapsql_statement_fuzzer` | a script run on a fresh database with every layout and index kind | 96,284 | 0 |

The server fuzzer found one bug when it was written (a result count that made a client allocate
too much); the others found none in these runs.

```bash
cmake --preset fuzz && cmake --build --preset fuzz
build/fuzz/tests/fuzz/mapsql_statement_fuzzer -dict=tests/fuzz/sql.dict -max_len=512 corpus/
```

## What the 2.0 work found

Writing the benchmark and the example apps for this release found what no test had: two ways a
second open of a file in the same process was refused (a relative path's registry key, and a
race with a connection that was closing), now fixed and tested; and the slow paths the
[benchmarks page](benchmarks.md) describes. Part 10's privilege tests had found, just before, a
read snapshot left open after a rollback.

## The 3.0 campaign

v3 rewrote much of what runs per row: in-place updates, batched index fetches, parallel scans,
joins, aggregates and top-N, a new B+tree entry format, wide DECIMAL sums, the planner's
decorrelation and join ordering. So before 3.0 every kind of campaign ran again, in release
builds, on the code as released (the last runs on the final commit).

| Run | Size | Result |
|---|---:|---|
| Differential against SQLite, 4 seeds | 12,000,000 queries | **11 wrong answers**, all on PAX tables with 3-row groups, and in 2.2.0 too: fixed (below) |
| The same 4 seeds after the fix | 12,000,000 queries | 0 differences |
| Final round, on the released code, 2 new seeds | 6,000,000 queries | 0 differences |
| Crash, model, equivalence, batch, parallel-scan, time-limit and file-format suites at `MAPSQL_TEST_SCALE=100`, 3 seeds | | passed, but for one new test that assumed a 64M-row join outlasts 1 s (fixed) |
| The same suites on the released code, 1 new seed | 43 tests | passed |
| `mapsql_parser_fuzzer`, 60 minutes, 2 workers | 3,528,719 inputs | 0 problems |
| `mapsql_json_fuzzer`, 60 minutes, 2 workers | 94,448,690 inputs | 0 problems |
| `mapsql_statement_fuzzer`, 60 minutes, 2 workers | 965,508 inputs | 0 problems |
| `mapsql_server_fuzzer`, 60 minutes, 2 workers | 341,866 inputs | 0 problems |
| ThreadSanitizer on the parallel, join, top-N, time-limit and server tests (CI) | every push | clean |

**What the differential found.** Inside an `AND` or `OR`, a constant that the evaluator skipped on
one batch (because no row needed it) kept the shorter fill of that batch, and a later, larger
batch read NULL past it. Only PAX tables with tiny row groups made batches of different sizes
in one scan, which is why no test had met it and 2.2.0 has it too. Fixed in 3.0, with
`ExpressionEvaluatorTest.AConstantSkippedOnASmallerBatchFillsTheRowsABiggerOneBringsBack`.

**Files from 2.2.0.** `tests/data/v2_2_0_layouts.db` was made by the `v2.2.0` tag's shell: every
layout, B+tree entries in 2.x's format, hash and zone-map indexes, a view, routines and an
overflow chain. `FormatCompatTest` opens it in 3.0, checks 2.2.0's own answers before and after
changes, and runs `Check()` on every table and index.

## Security review (3.0)

Everything v3 changed was reviewed for what it exposes, in the style of 2.0's review (the
[server reference](../reference/server.md) has that one). Severity is for a server reachable from
a network.

| Change | Finding | Severity | Status |
|---|---|---|---|
| Statements had no end | An endless statement stalled `mapsqld` | High | **Fixed**: a 60 s limit by default, `mapsql_interrupt` embedded. A logged-in user can still keep the server busy for the limit per statement; per-connection execution would end that (v4.0) |
| `Socket::Listen` (since 2.0, found in 3.0) | On Windows `SO_REUSEADDR` let another program bind `mapsqld`'s port and take its connections | Medium | **Fixed**: `SO_EXCLUSIVEADDRUSE` |
| Hash joins and GROUP BY | Keys hashed with a fixed function could be chosen to share buckets and make a join quadratic | Low | **Fixed**: a seed per process from the OS's random source |
| `CREATE INDEX` in key order | Holds up to 512 MB of entries while it sorts | Low | By design: one statement at a time on a server, and the time limit stops a huge build |
| The server's sync thread | An answer must not leave before the sync that covers what it saw, and a failed sync must not answer | — | Reviewed and tested (a held log sync), ThreadSanitizer clean |
| Pages read without the store's lock, the log synced without it | A checkpoint or a log restart racing a reader or a sync | — | Reviewed: a checkpoint writes only pages no snapshot can need; the crash and model campaigns ran at scale |
| Parallel scans, joins, aggregates, top-N | Data races between workers sharing the cache | — | Reviewed; ThreadSanitizer on every push; only outside writing transactions |
| B+tree keyed values, key-length hints | A damaged file | Low | Tested as damage, and with 2.2.0's files. Database files are trusted input: no fuzzer reads them yet (v4.0) |
| Wide DECIMALs, in-place UPDATE, batched log frames | Wrong answers or lost commits | — | The differential, crash and model campaigns above |
| `mapsql_interrupt` | Called while the connection closes | Low | Documented: as with SQLite's, the caller must not close the connection meanwhile |
| The expression evaluator (since 2.x) | A constant inside AND/OR could read NULL: wrong answers | — | **Fixed** (found by the differential) |
