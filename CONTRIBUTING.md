# Contributing to MapSQL

## Build and test

```bash
cmake --preset dev  && cmake --build --preset dev  && ctest --preset dev
cmake --preset asan && cmake --build --preset asan && ctest --preset asan   # AddressSanitizer + UBSan
```

The `dev` and `asan` presets treat compiler warnings as errors. Before committing, run
`tools/verify.sh`: it checks formatting and builds and tests the dev, ASan (GCC and Clang) and
release configurations, printing one line for each.

Randomized tests run a fixed amount of work by default; `MAPSQL_TEST_SCALE=40` runs forty times
as much, and `MAPSQL_TEST_SEED=<n>` replays a seed. The `fuzz` preset (Clang) builds the libFuzzer
targets in `tests/fuzz/`.

## Code conventions

- **Language:** C++20. The core library in `src/` has no third-party dependencies.
- **Files:** headers are `.h` and start with `#pragma once`; implementations are `.cpp`. Headers contain only declarations, templates, and `inline` or `constexpr` definitions.
- **Namespaces:** everything lives in `mapsql`. File-local helpers go in an anonymous namespace.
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

One logical change per commit, with a short imperative subject line (for example, `Add string interner`).
