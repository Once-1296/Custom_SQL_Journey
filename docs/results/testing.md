# Testing campaigns

MapSQL is tested by its spec (golden files and sqllogictest files a person reviewed), by about
920 unit and integration tests run on five platforms for every push, and by the long campaigns on
this page, run for the 2.0 release in a release build (and the fuzzers under ASan and UBSan).
Most of the campaign ran while the last performance work was going on; a final round on the
released code repeated each kind of run.

## The test suite, on every push

| Where | What |
|---|---|
| Linux GCC, Linux GCC + ASan + UBSan, Linux Clang + ASan + UBSan, macOS Clang, Windows MSVC | the whole suite, about 970 tests, warnings as errors |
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
