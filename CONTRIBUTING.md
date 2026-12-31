# Contributing to MapSQL

MapSQL accepts three kinds of contribution: **bug fixes**, **performance improvements** and
**features**. Each goes through the same pipeline, and each step has one thing it must show:

| Step | Bug | Performance | Feature |
|---|---|---|---|
| 1. Issue | a reproduction that fails today | a measurement of the gap | a proposal with a use case |
| 2. Triage | a maintainer reproduces it: `confirmed` | the numbers are reproduced: `confirmed` | the design is agreed: `accepted` |
| 3. Pull request | a test that fails without the fix | before/after numbers, no regression elsewhere | tests, docs, compatibility notes |
| 4. Review and CI | every CI job green | the same, plus the instruction-count gate | the same |

A pull request without an issue at step 2 is closed with a pointer here. Typos, broken links and
small documentation fixes are the one exception: open the pull request directly.

**Security problems never go in a public issue.** See [SECURITY.md](SECURITY.md).

---

## 1. Open an issue

Use one of the issue forms (**New issue** on GitHub). They ask for what triage needs. Blank
issues are switched off.

### A bug report must reproduce

A report is ready when someone else can run it and see the failure. Give:

- **The version** (`mapsql --version`, or the package version for a binding) and the platform
  (OS, CPU, compiler or language runtime).
- **A minimal reproduction** that starts from nothing: a SQL script that runs in the shell
  against a new database,

  ```bash
  rm -f repro.db && mapsql repro.db < repro.sql
  ```

  or, for a binding, the shortest program that shows it. Include the layout map if the table
  uses one. A reproduction that needs a large file should generate that file in the script.
- **What happened and what you expected**, with the exact output and error code. For a wrong
  answer, say what another engine returns for the same query (SQLite or PostgreSQL), if you can
  check.
- **Whether it reproduces every time.** For a crash, a sanitizer build's report helps most:
  `cmake --preset asan && cmake --build --preset asan`.

Reports that can't be reproduced get the `needs-repro` label. If no reproduction follows within
14 days, they are closed. They can be reopened once one exists.

### A performance report must measure

Give the workload (schema, data size or a generator, the queries), the numbers for MapSQL and for
whatever you compare it with, the machine, and how you measured (best of several runs, warm or
cold cache). MapSQL's own tools make the numbers reproducible:

- `mapsql_bench` (the `bench` preset) runs the synthetic suites against SQLite, DuckDB and
  PostgreSQL;
- `tools/perf/instructions.py` counts instructions per operation under Cachegrind, the same on
  every run.

### A feature starts as a proposal

Describe the use case first (what you are building and why existing SQL doesn't do it), then the
proposed syntax or API, what it changes in the file format, the wire protocol or the bindings,
and what other engines do. A feature that changes the file format or the protocol needs
`accepted` before any code is written, because those are compatibility promises (files from 2.2
and later open in every later version).

---

## 2. Triage

A maintainer runs the reproduction or the measurement and labels the issue: `confirmed` (bug or
performance gap reproduced), `accepted` (feature design agreed), `needs-repro`, `duplicate` or
`wontfix` with the reason. Only `confirmed` and `accepted` issues are ready for a pull request.
Say on the issue that you are working on it, so two people don't.

---

## 3. Open a pull request

Branch from `main`, one logical change per pull request, and fill in the pull request template.
What each kind must include:

### Bug fixes

- **A test that fails without the fix and passes with it**, in the file that tests that code
  (see Tests below). The pull request says how you checked that it fails without the fix (for
  example by reverting the fix locally). Prefer a declarative test: a `.test` file under
  `tests/sql/` (SQL in, expected output out) over C++.
- A wrong answer also gets a case that compares with SQLite where SQLite agrees, as the
  differential test does.

### Performance improvements

- **Numbers before and after**, from the same machine and build type (release):
  - instructions per operation: `tools/perf/instructions.py --profile
    build/release/tests/mapsql_profile --json before.json`, then the same after;
  - wall clock: `tools/perf/bench_stages.sh OUT 2 old=PATH/mapsql_bench new=PATH/mapsql_bench`,
    which runs both builds interleaved for two rounds; compare the better round of each.
- **No regression elsewhere**: CI fails if any workload executes more than 3% more instructions
  than `tests/bench/instructions.json` holds for GCC 14. To reproduce CI's counts exactly, run
  `tools/perf/ci14/run.sh check HEAD` (Docker, Ubuntu 24.04, GCC 14).
- A gain under about 3% of wall clock is below the machine's noise: show it with instruction
  counts.
- Every answer stays the same: the tests and the differential pass.

### Features

- Tests for each behaviour, with a negative test for each error path.
- Documentation in `docs/` (the guide or reference page it belongs to) and a line in
  `docs/release-notes.md` under the next version.
- Compatibility: a file written before the change still opens (`FormatCompatTest` has the
  fixtures), and the bindings still work.

### Before you push

```bash
tools/verify.sh
```

It checks formatting, then builds and tests the dev, ASan (GCC and Clang) and release
configurations, printing one line each. All four must pass. CI also runs ThreadSanitizer,
Windows (MSVC), macOS (Clang), the packages and the instruction counts.

---

## Build and test

```bash
cmake --preset dev  && cmake --build --preset dev  && ctest --preset dev
cmake --preset asan && cmake --build --preset asan && ctest --preset asan   # AddressSanitizer + UBSan
```

The `dev` and `asan` presets treat compiler warnings as errors.

Randomized tests run a fixed amount of work by default; `MAPSQL_TEST_SCALE=40` runs forty times
as much, and `MAPSQL_TEST_SEED=<n>` replays a seed. The `fuzz` preset (Clang) builds the libFuzzer
targets in `tests/fuzz/`.

## Code conventions

- **Language:** C++20. The core library in `src/` has no third-party dependencies.
- **Files:** headers are `.h` and start with `#pragma once`; implementations are `.cpp`. Headers contain only declarations, templates, and `inline` or `constexpr` definitions.
- **Namespaces:** everything lives in `mapsql`. File-local helpers go in an anonymous namespace, with names unique across `src/` (the amalgamation puts every `.cpp` in one file).
- **Naming:**
  - `PascalCase` for types and functions.
  - `snake_case` for variables and parameters; `snake_case_` for private members.
  - `kPascalCase` for constants and enumerators.
  - LLVM-style casting keeps LLVM's names: `isa`, `cast`, `dyn_cast`, `classof`.
- **Errors are values:** a function that can fail returns `Status` or `Result<T>`, both `[[nodiscard]]`. Exceptions are not used for control flow and never cross the C API.
- **Assertions are for bugs:** `assert` checks invariants that only a MapSQL bug can break. Anything a user, a query or a file's contents can trigger returns a `Status` instead.
- **No C++ RTTI:** no `dynamic_cast` or `typeid`. Everything builds with `-fno-rtti`; use `isa`/`cast`/`dyn_cast` on `Kind`-tagged hierarchies instead.
- **Ownership is explicit:** use values or `std::unique_ptr`, never a raw owning `new`.
- **Formatting:** `clang-format` with the repository's `.clang-format`.

## Tests

- Unit tests mirror the source tree: `src/common/foo.cpp` is tested by `tests/unit/common/foo_test.cpp`.
- Each test checks one behavior and is named after it, e.g. `TEST(LexerTest, UnterminatedStringIsAnError)`.
- Every error path gets a negative test next to the positive ones.
- To check that an `assert` fires, use `MAPSQL_EXPECT_ASSERT_FAILURE` from `tests/support/expect_assert.h`, in a test suite whose name ends in `DeathTest`. Release builds skip these tests.
- Language behavior is tested with declarative files (SQL in, expected output out) rather than C++ where possible.
- Randomized tests take their seed from `test::TestSeed()` and report it with `SCOPED_TRACE(test::DescribeSeed(seed))`; both live in `tests/support/random.h`. The seed is fixed by default; run with `MAPSQL_TEST_SEED=<seed>` to replay a failure or explore new inputs.

## Commits

One logical change per commit, with a short imperative subject line (for example, `Add string
interner`). A commit that changes speed says by how much in its message, with the measurement.
