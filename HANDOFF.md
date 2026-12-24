# Handoff: MapSQL v2, after Part 3

This guide is for an agent starting **Part 4 (the query engine)** with no memory of earlier work.
Read it in full before touching code. It covers who you work with and how, what exists, how it
fits together, how to build and test it, what is unfinished, and a plan for Part 4.

Written 2026-12-24, at the end of Part 3 (branch `v2/part_3`).

---

## 0. First steps

1. `git switch v2/part_3` and read this whole file.
2. **Check CI.** The branches were pushed on 2026-12-24, but **no CI run started**, even after
   two more pushes. GitHub never registered the workflow (`gh api
   repos/Once-1296/Custom_SQL_Journey/actions/workflows` listed only Pages), although Actions is
   enabled for the repository, the repository is public and not a fork, the YAML is valid, no
   commit says `[skip ci]`, and githubstatus.com showed no incident. Ask the user whether the
   Actions tab shows a notice explaining why (an account-level setting, for example). Once runs
   start: `gh api "repos/Once-1296/Custom_SQL_Journey/actions/runs?branch=v2/part_3"` lists them
   (`gh run list --workflow` fails until `ci.yml` is on `main`), and `gh run view <run-id>
   --log-failed` shows errors. macOS and Windows (MSVC) have never built this code, so expect
   fixes there; make them on `v2/part_3`, run `tools/verify.sh`, commit, push, repeat until green.

   *Checked again at the Part 4 check-in (2026-12-24), still no runs.* The user sees no workflow
   named CI in the Actions tab (expected: the tab lists only workflows on `main` or ones that have
   run). Ruled out as well: the remote `ci.yml` is the same blob as the local one; no commit
   message has any skip marker (`[skip ci]`, `[ci skip]`, `[no ci]`, `[skip actions]`,
   `[actions skip]`, `skip-checks`); GitHub recorded the push of `a18ce12b` (a `PushEvent` that
   changed `ci.yml`); the `gh` token has the `workflow` scope; the repository and profile are
   visible signed out (no spam flag). The head commit has check suites from Vercel and Render but
   **none from GitHub Actions**, so Actions never evaluated the workflow. The next diagnostic
   needs the user's permission: put `ci.yml` on `main`, which registers the workflow and makes
   `gh workflow run ci.yml --ref v2/part_3` either start a run or return an explicit error.
3. Check in with the user: summarize the state and ask the questions in section 9. *(Done on
   2026-12-24; the answers are in section 2.)*
4. `git switch -c v2/part_4` and follow the plan in section 7. *(Started on 2026-12-24.)*

---

## 1. The project and the people

**Custom SQL Journey** is the user's educational C++ database. v1 (`bsql`, "basic SQL") is
finished and lives on `main`. **v2, named MapSQL**, is a from-scratch rewrite aimed at real use.
Its distinctive feature: **each table's physical storage layout is chosen by a small JSON file (a
layout map)**, from row-oriented through hybrid column groups and PAX to column-oriented, while
queries stay plain SQL.

v2 goals, as the user set them: common DDL, DML, DCL and queries; ACID transactions; CRUD;
embedded *and* client–server modes from one C API; lightweight bindings for C, C++, Python,
JavaScript/TypeScript (Node, Bun, Deno), Rust and Go, each with a guide; detailed language docs;
large-scale randomized testing.

### The user

- GitHub `Once-1296`. An IT student whose strongest language is C++. Learning-driven: they want to
  understand trade-offs, so explain *why*, not only *what*. Use **they/them**.
- **Never edit `documentation/`.** It is the user's LaTeX book, carried over from v1; they write
  its chapters themselves.
- **Pushing**: the user allowed pushing the Part 1–3 branches, and `v2/part_1`, `v2/part_2` and
  `v2/part_3` are on GitHub (`origin`); pushing CI fixes to them is fine. Ask before pushing a new
  branch such as `v2/part_4`, and never open pull requests or change `main` unless asked. Each
  part branches from the previous one.
- The user's email is for identifying them only (e.g. git authorship). Never put it in requests to
  outside services (an earlier attempt to use it in a crates.io User-Agent was rightly blocked).
- Commit messages: a short imperative subject, a body explaining what and why, then exactly:

  ```
  Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>
  Claude-Session: https://claude.ai/code/session_01SSagNZzjNU7jgFUVqGxS2j
  ```

  (If a newer system reminder gives different attribution lines, follow the reminder.)

### How the work is split

**Claude builds and writes the tests; the user reviews the tests**, which act as the spec. So:

- Keep tests readable and declarative where possible: golden files (`tests/lexer/`,
  `tests/parser/`) over C++ assertions, one behavior per test, test names that read as sentences.
- Every error path gets a negative test with its exact message.
- Decisions the user hasn't reviewed are recorded as **"pending review"** tables at the end of the
  relevant doc chapter. Don't silently change an accepted decision; propose changes.
- Parts 1–3 were done autonomously at the user's request ("complete part 1 to 3 then create a
  comprehensive guide"). For Part 4, **check in with the user at the start**: summarize this
  state, list the pending-review decisions they may want to look at, and ask the open questions in
  section 9 before building.

---

## 2. Decisions

### Accepted by the user

| Topic | Decision |
|---|---|
| Name | MapSQL. Namespace `mapsql`, C prefix `mapsql_`, shell `mapsql`, server `mapsqld`. PyPI, crates.io names free; npm `mapsql` is an empty 2018 placeholder (use a scope such as `@mapsql/…`). |
| Deployment | Embedded and client–server, both from the start (one C API; URIs `file:…` or `mapsql://user@host:port/db`). |
| Language | Standard SQL plus a scripting layer (variables, IF, WHILE, FOR, functions, procedures). |
| Layout JSON | Physical layout only. Columns, types and constraints stay in SQL. The JSON is validated and copied into the catalog, so the database file is self-contained. (A live map re-read on open gives no speedup.) |
| Lexical structure | `docs/reference/lexical-structure.md` in full, including: `^` is bitwise XOR and `**` is power (Python style, with a `POWER()` function too). |
| CRTP | "CRTP (for uptr)" means the Curiously Recurring Template Pattern for class hierarchies owned through `std::unique_ptr`: a CRTP base gives each derived class its boilerplate, such as a `Clone()` that returns a `std::unique_ptr` and the `Kind` constant behind `classof`. Use it in Part 4 (section 8). |
| SQLite in tests | Approved: the test build may build SQLite for differential testing. The core library stays dependency-free. |
| CI | `.github/workflows/ci.yml` runs on every pushed branch and on pull requests: Linux GCC (Debug, ASan), Linux Clang (ASan), macOS and Windows MSVC. `main` has no workflow. |
| Engineering wish list | Pratt parser, CRTP, lexer lookahead, cache testing, negative tests, a delimiter-based CLI (instead of v1's vim-style one), `switch` over if/else chains, `.h` + `.cpp` instead of `.hpp`, string interning, red-green tree, struct tagging, LLVM-style RTTI. See section 8 for what is done. |

### Accepted at the Part 4 check-in (2026-12-24)

These were made without a review stop in Parts 1–3. The user accepted all of them as written; each
chapter ends with its own "Decisions" table. Summary:

- **`docs/reference/expressions.md`**: comparisons (and BETWEEN, IN, LIKE, IS) don't chain;
  `**` binds tighter than unary minus and groups right to left; bitwise operators bind tighter
  than comparisons; `||` binds looser than arithmetic but tighter than comparisons.
- **`docs/reference/types.md`**: strict typing (no implicit text ↔ number); DECIMAL up to 18
  digits in 8 bytes; decimal literals are exact DECIMAL; integer literals are BIGINT; VARCHAR(n)
  counts characters and never truncates; no time zones; binary text ordering; no NaN or infinity.
- **`docs/reference/statements.md`**: `BEGIN` only starts transactions (function bodies are
  `AS BEGIN … END`); `LET` declares and `SET` assigns; `END IF/WHILE/FOR/TRY`; `FOR i IN 1 TO 10`;
  `TRY … CATCH`; inline layout JSON when the string starts with `{`; INTERSECT binds tighter; no
  NATURAL JOIN; the last top-level `;` is optional.
- **`docs/internals/storage.md`**: one page size per database (4 KiB default); CRC-32C on every
  page (over the page number too); little-endian; CLOCK eviction; pin conflicts are assertions
  until Part 9; free list linked through free pages; NULLs keep their space in records.
- **`docs/reference/layouts.md`**: two group formats with presets; encodings in a top-level
  object; per-page dictionaries; row groups of 2,048; delete bitmaps with update = delete +
  append; unknown keys are errors; the page size belongs to the database.
- Also: the parser's 200-level nesting limit; error codes (section 5).

At the same check-in the user chose:

| Topic | Decision |
|---|---|
| Shell output | A psql-style table by default, plus `.mode csv\|json`. `NULL` prints as `NULL`, changeable with `.nullvalue TEXT` (psql and sqlite3 print an empty cell, which looks like `''`). |
| Row IDs | An UPDATE gives the row a new ID (delete + append), and IDs never appear in SQL, so stable IDs can come later without changing any query (`docs/internals/storage.md`). |
| NULL order | `NULL` sorts as the smallest value: first ascending, last descending, as in SQLite. `NULLS FIRST`/`NULLS LAST` override it (`docs/reference/types.md`). |

---

## 3. What exists

| Part | Branch | State |
|---|---|---|
| 1. Foundations and parser | `v2/part_1` | Done |
| 2. Storage v2 | `v2/part_2` | Done |
| 3. Layout maps and catalog | `v2/part_3` | Done |
| 4. Query engine | `v2/part_4` (from `v2/part_3`; local until the user agrees to push it) | **In progress** |
| 5–11 | | See `ROADMAP.md` |

Numbers at the end of Part 3: about 14,700 lines in `src/` and `tools/`, 10,300 in `tests/`, and
1,700 of docs. **503 tests** pass with no warnings in Debug (`-Werror`), ASan + UBSan (GCC and
Clang) and Release. Fuzzing: the parser fuzzer ran 417,000 inputs clean; the JSON/layout fuzzer
found one bug (fixed, with a regression test) and then ran 17.8 million inputs clean. The storage
model tests ran about 6.4 million operations at `MAPSQL_TEST_SCALE=40`.

**CI** (`.github/workflows/ci.yml`) has **not run yet**: pushing the branches on 2026-12-24
didn't start it (section 0). The Windows `File` code (`src/storage/file.cpp`) had
never been compiled, and MSVC's `/W4 /WX` may flag conversions that GCC and Clang accept.

### Repository map

```
CMakeLists.txt, CMakePresets.json   presets: dev, release, asan, fuzz (Clang)
cmake/MapsqlOptions.cmake           warnings, no-RTTI, sanitizers, fuzzer flags (per target)
ROADMAP.md                          the plan, decisions, and per-part status
HANDOFF.md                          this file
docs/
  index.md                          docs home
  reference/lexical-structure.md    tokens
  reference/expressions.md          precedence and expression forms
  reference/types.md                types, NULL, conversions, operators
  reference/statements.md           full grammar incl. scripting
  reference/layouts.md              layout maps (its JSON examples are tested)
  internals/storage.md              byte-level file format
  layout.schema.json                JSON Schema for layout maps
documentation/                      THE USER'S BOOK: never edit
src/
  common/   status.h (Status, Result<T>, ErrorCode, MAPSQL_RETURN_IF_ERROR, MAPSQL_ASSIGN_OR_RETURN)
            strong_id.h (StrongId<Tag, Rep>)   casting.h (isa/cast/dyn_cast)   arena.h   interner.h
            utf8.h   source_text.h (SourceSpan, LineIndex)   diagnostic.h (Diagnostic, RenderDiagnostic)
            crc32c.h   endian.h (StoreLe/LoadLe)   json.h (JsonValue, ParseJson, WriteJson)   version.h
  parser/   token_kinds.def, token.h, lexer.h      lossless lexer with trivia tokens
            node_kinds.def, syntax_tree.h           red-green tree, GreenBuilder, DumpTree
            parser.h                                ParseScript, ParseExpression (Pratt + recursive descent)
            ast.h                                   typed views over syntax nodes, Parenthesize()
  types/    type.h (TypeId, LogicalType)   value.h (Value)   datetime.h (civil dates, formatting)
  storage/  file.h (File, OsFile, MemoryFile)   page.h (PageId, PageType, page header)
            page_file.h (checksummed pages, FileHeader)   buffer_pool.h (ReadGuard, WriteGuard)
            pager.h (Pager)   slotted_page.h   overflow.h   value_codec.h   record.h (RecordFormat)
  layout/   layout.h (Layout, ParseLayout, BuiltInLayout, LayoutToJson)
  table/    column_page.h (column-format pages)   table_store.h (TableStore, RowId, RowBatch)
  catalog/  database.h (Database, Table, TableSchema, ColumnSchema)
  engine/   session.h (Session, StatementResult): runs statements; Part 4 extends this
tools/cli/  shell.h/.cpp (RunShell, testable), main.cpp (`mapsql [FILE] [-c TEXT]`)
tools/verify.sh                     format check + 4 build configurations; run before every commit
tests/
  CMakeLists.txt                    one binary, mapsql_unit_tests; GoogleTest 1.17.0 via FetchContent
  support/   expect_assert.h (death tests)   random.h (TestSeed, TestScale)   golden.h (case files)
             tree_checks.h   bytes.h   fault_injecting_file.h   random_values.h
  lexer/*.test, parser/*.test       golden cases (format in their README.md)
  unit/<module>/*_test.cpp          mirrors src/
  fuzz/                             parser and JSON fuzzers, dictionaries
```

---

## 4. How it fits together

```
SQL text ──Lex──▶ tokens ──ParseScript──▶ SyntaxTree (red-green) ──ast:: views──▶ Session::Execute
                                                                                     │
                     ┌───────────────────────────────────────────────────────────────┘
                     ▼
              Database ── catalog (system tables mapsql_tables, mapsql_columns)
                 │
               Table ── TableStore ── row groups ── blocks: row-format (RecordFormat in SlottedPages)
                 │                                      or column-format (ColumnPage mini-pages)
                 ▼
               Pager ── BufferPool (CLOCK, guards) ── PageFile (CRC-32C) ── File (OS or memory)
```

### Parser (Part 1)

- `ParseScript(text)` returns a `Result<SyntaxTree>`: it fails only for texts of 4 GiB or more.
  Syntax errors are `tree.Diagnostics()`. The parser recovers (panic mode at `;` and block ends),
  so a tree always exists and rebuilds the input byte for byte.
- `tree.EndedEarly()` says the text ran out mid-statement (the shell uses it to wait for more lines).
- Walk statements with `ast::Script(tree.Root()).Statements()`. Each is a `const SyntaxNode*` whose
  `Kind()` is a `NodeKind` (see `src/parser/node_kinds.def` for all ~120 kinds).
- Typed views (rust-analyzer style): `ast::SelectCore core(node)`, or
  `ast::BinaryExpr::Cast(node)` returning `std::optional`. `isa<ast::Expr>(node)` works through
  `classof`. Views exist for names, every expression kind, `SelectCore`, `SelectItem`, `Query`,
  `OrderItem`, `CreateTableStmt`, `ColumnDef`, `LayoutClause`, `InsertStmt`, `UpdateStmt`,
  `Assignment`, `DeleteStmt`, `SetLayout`, `DropTableStmt`, `AlterTableStmt` and `ShowStmt`. Add
  more in `ast.h`/`ast.cpp` as Part 4 needs them, following the `MAPSQL_AST_VIEW` pattern.
- `ast::Name::Value()` folds unquoted names to lower case and unquotes quoted ones. Literal text is
  raw (`'it''s'`); `UnquoteString`/`UnquoteName` in `token.h` decode. Numeric literal parsing
  (`0xFF`, `1_000`, decimals, exponents) is **not** done yet: the binder must turn literal text
  into `Value`s per the types chapter.
- `ast::Parenthesize(node)` prints an expression fully parenthesized (handy in tests and EXPLAIN).
- To see a tree, run `printf '.ast on\nSELECT 1 + 2;\n' | build/dev/tools/cli/mapsql`.

### Storage (Part 2)

- `Pager::Create(file, {page_size, cache_pages})` / `Pager::Open(file, options)`. `Allocate(type)`
  returns a `WriteGuard` (zeroed page with its type set); `Free(id)`; `Read(id[, expected_type])`
  and `Write(id[, expected_type])` return guards; `Root(slot)`/`SetRoot(slot, id)` are 16 header
  slots (the catalog uses 0 and 1); `Flush()` writes dirty pages, syncs, writes the header, syncs.
- Guards pin pages. One `WriteGuard` or many `ReadGuard`s per page, enforced by `assert` (MapSQL
  is single-threaded until Part 9). Keep few pages pinned: a pinned-out pool returns
  `kResourceExhausted`.
- Bad page IDs, checksums, types or inconsistent structures are `kCorruption` with messages
  starting "the database file is damaged: …". Asserts are only for MapSQL bugs.
- `RecordFormat` (row-major records), `SlottedPage`, overflow chains (`WriteOverflow`,
  `ReadOverflow`, `RewriteOverflow`, `FreeOverflow`) and `value_codec.h` (how each type is stored)
  are building blocks. `docs/internals/storage.md` has every byte layout.
- `LogicalType::FromSql(name, args)` and `LogicalType::Parse(ToString())`; `Value` is a single
  value (NULL-able, with its type). `IsStorableAs(value, column_type)` is the storage-level
  type check.
- **No WAL, no locking, no atomicity**: a crash or I/O error mid-change can leave the file
  inconsistent. `TableStore` refuses further changes after a half-done append. Part 9 fixes this.

### Layouts, tables and the catalog (Part 3)

- `ParseLayout(json, column_names)` → `Layout{kind, row_group_size, groups, encodings}`.
  `BuiltInLayout("column", n)`, `RowLayout(n)`, `LayoutToJsonText(layout, names, pretty)`.
- `TableStore`: `Append(row) → RowId`, `Delete(id)`, `IsLive(id)`, `Get(id, columns, out)`,
  `ReadRowGroup(index, columns, RowBatch&)` (the batch interface: live row IDs plus one
  `std::vector<Value>` per requested column), `Scan(columns, visit)`, `Truncate()`, `Drop()`.
  Rows are append-only; `RowId = row_group × row_group_size + position`.
- `Database::Create/Open/OpenPath/InMemory`; `CreateTable(TableSchema, Layout)`, `DropTable`,
  `FindTable`, `Tables()`, `ChangeLayout` (rewrites; **row IDs change**), `LayoutJson`, `Flush()`.
  The destructor flushes, ignoring errors.
- `Table`: `Columns()`, `FindColumn(name)`, `CheckRow(row)` (count, type, NOT NULL, VARCHAR
  length, DECIMAL precision; never converts), `Insert`, `Delete`, `Update` (**returns a new
  RowId**: delete + append), `Get`, `Scan`, `Truncate`, `RowCount()`.
- `ColumnSchema{name, type, not_null, default_sql}`: `default_sql` is the DEFAULT expression's SQL
  text, stored for Part 4 to parse (`ParseExpression`) and evaluate.
- `Session(database).Execute(statement)` runs CREATE TABLE, DROP TABLE, ALTER TABLE … SET LAYOUT
  and SHOW TABLES/COLUMNS/LAYOUT; everything else returns `kNotSupported` naming its part
  (`NotSupported()` in `session.cpp`). It flushes after each statement that changes something.
  `Session::Run(sql)` parses and runs a script (used by tests and, later, bindings).
- The shell (`tools/cli/shell.cpp`) prints `StatementResult` rows as aligned tables and `text` as
  is; errors go to stderr as `error: …`, syntax errors rustc-style with the source line.

---

## 5. Conventions

Read `CONTRIBUTING.md`; the key points:

- C++20, no third-party dependencies in `src/`. `.h` + `.cpp`, `#pragma once`, everything in
  `namespace mapsql`, file-local helpers in an anonymous namespace.
- Names: `PascalCase` types and functions, `snake_case` variables, `snake_case_` members,
  `kPascalCase` constants and enumerators.
- **Errors are values**: `Status` / `Result<T>` (both `[[nodiscard]]`), with
  `MAPSQL_RETURN_IF_ERROR(expr)` and `MAPSQL_ASSIGN_OR_RETURN(lhs, expr)` (once per line). No
  exceptions for control flow. `assert` only for invariants a MapSQL bug could break; anything a
  user, query or file can trigger returns a Status.
- Error codes (`src/common/status.h`): kSyntaxError, kNotFound, kAlreadyExists, kTypeError,
  kDataError, kConstraintViolation, kIoError, kCorruption, kBusy, kPermissionDenied,
  kInvalidArgument, kNotSupported, kInternal, kResourceExhausted (added in Part 2). The numbers
  become ABI in Part 6.
- Messages are plain English sentences in lower case without a final period, quoting SQL with
  backticks: "expected `,` or `)`, found `FROM`", "there is no table orders".
- **No C++ RTTI** (`-fno-rtti` everywhere, GoogleTest included): use `Kind` tags with `classof`
  and `isa`/`cast`/`dyn_cast` from `common/casting.h`. Virtual functions are fine (`File`).
- Prefer `switch` over if/else chains on enums (the user asked for it).
- Strict warnings: `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion
  -Wold-style-cast …` with `-Werror` in dev and asan. Variables used only in `assert` need
  `[[maybe_unused]]` (release builds warn otherwise).
- `clang-format` with the repo's `.clang-format` (Allman braces, 100 columns). Watch string
  literals with hex escapes: `"\xC3\xA9t"` is fine, but avoid `"\xE9t"`-style escapes that
  swallow the next hex digit.
- X-macro `.def` files for token kinds and node kinds; `StrongId<Tag>` for IDs
  (PageId, FrameId, RowId).

### Tests

- One GoogleTest binary; `gtest_discover_tests(... DISCOVERY_MODE PRE_TEST)` so new golden cases
  appear without a rebuild. Unit tests mirror `src/`. Name them `TEST(ThingTest,
  BehaviorAsASentence)`.
- **Golden files** (`tests/lexer/*.test`, `tests/parser/*.test`): cases `=== title`, input,
  `---`, expected output. The `[expr]` title option parses an expression. Runners:
  `tests/unit/parser/{lexer,parser}_golden_test.cpp` using `tests/support/golden.h`. There is no
  automatic update mode yet; when a deliberate change alters output, the failure shows the
  actual text. Adding `MAPSQL_UPDATE_GOLDEN=1` would be a welcome improvement.
- **Randomized tests** take `test::TestSeed()` (env `MAPSQL_TEST_SEED`, fixed default 20261224) and
  report it via `SCOPED_TRACE(test::DescribeSeed(seed))`. Work scales with `test::TestScale()`
  (env `MAPSQL_TEST_SCALE`, default 1). Run long campaigns in a release build:
  `MAPSQL_TEST_SCALE=40 build/release/tests/mapsql_unit_tests --gtest_filter='*Model*'`.
- **Model-based tests** compare against a simple reference (a `std::map`): see `PagerModelTest`,
  `SlottedPageModelTest`, `TableStoreModelTest`. **Property tests**: `LayoutEquivalenceTest`
  (all layouts read back identically). Follow these patterns.
- **Fault injection**: `tests/support/fault_injecting_file.h` fails chosen operations
  (`FailOperations(op, skip, count)`) and simulates power loss at 512-byte-sector granularity
  (`SimulateCrash(rng)`). It is ready for Part 9's crash tests.
- **Death tests**: `MAPSQL_EXPECT_ASSERT_FAILURE(stmt)` in a suite whose name ends in `DeathTest`;
  skipped in release builds.
- **Mutation checks**: after writing tests for a module, deliberately break the code in a few
  ways (one at a time), rebuild, and confirm a test fails; restore the code. This found weak spots
  in every part so far. A throwaway Python script that does replace → build → run filtered tests
  → restore works well (keep it out of the repo).
- **Fuzzers** (`cmake --preset fuzz && cmake --build --preset fuzz`, needs Clang):
  `build/fuzz/tests/fuzz/mapsql_parser_fuzzer -dict=tests/fuzz/sql.dict -max_len=1024 CORPUS` and
  `mapsql_json_fuzzer -dict=tests/fuzz/json.dict`. Seed the parser corpus from the golden inputs.
  Use single-process mode (`-max_total_time=N`); `-fork` printed nothing useful here.

### Build and verify

```bash
cmake --preset dev && cmake --build --preset dev && ctest --preset dev
tools/verify.sh                 # before every commit: format + dev, asan, asan-clang, release
tools/verify.sh dev asan        # a subset
```

The first configure downloads GoogleTest. Verification takes several minutes; the slowest tests
are the model tests under ASan.

---

## 6. Known gaps and technical debt

- **Atomicity and durability** (Part 9): no WAL; the buffer pool writes dirty pages on eviction,
  so even a clean shutdown after a failure can persist half-done changes. No file locking: two
  processes can open one database and corrupt it.
- **Performance is not tuned**: reads go through `Value` objects (a `std::string` per text
  value); `TableStore::Get` walks block chains and decodes whole column pages; `Session` flushes
  (two fsyncs) after every DDL statement. Part 4's vectorized executor wants a real column-vector
  type (see section 7).
- **Literal and date parsing** don't exist yet: only formatting (`types/datetime.h`) does.
- **The parser doesn't intern names**: `common/interner.h` exists and is tested but unused; the
  binder is a natural place for it.
- **Constraints**: only NOT NULL is enforced (in `Table::CheckRow`). PRIMARY KEY, UNIQUE, CHECK
  and FOREIGN KEY are parsed but rejected by the session ("arrive in Part 4").
- **ALTER TABLE**: only SET LAYOUT works. Adding or dropping a column must also update the
  layout (groups hold column positions): rewrite with a new layout, or add a group for the new
  column.
- **Row IDs aren't stable**: an update and `ChangeLayout` give rows new IDs. Indexes (Part 8)
  must account for this.
- **Deleted rows' space is never reclaimed** (no vacuum), and the file never shrinks.
- **Windows file code is untested**, and CI hasn't run yet (section 0).
- **Docs site**: `docs/` is plain Markdown; MkDocs Material and `mike` versioning are planned
  (ROADMAP "Documentation"), not set up.

---

## 7. Part 4 plan: the query engine

ROADMAP Part 4: binder, logical plans, a rule-based optimizer, a vectorized executor; queries
(joins, GROUP BY/HAVING, aggregates, subqueries, set operations, CASE, LIKE, IN, BETWEEN,
DISTINCT, LIMIT/OFFSET); writes (INSERT with column lists, multiple rows and INSERT … SELECT,
UPDATE, DELETE, TRUNCATE); schema (CREATE/DROP/ALTER TABLE with NOT NULL, DEFAULT, CHECK, UNIQUE,
PRIMARY KEY, FOREIGN KEY); the full shell. **Done when** more than a million random queries show
zero differences against SQLite.

Suggested order, each step committed with its tests:

1. **Literals and values.** Parse numeric literals (decimal, hex, underscores, DECIMAL vs DOUBLE
   per the types chapter), strings and blobs into `Value`s. Add `ParseDate/ParseTime/
   ParseTimestamp` next to the formatters in `types/datetime.h`.
2. **Expression evaluation** on single `Value`s first: arithmetic with overflow checks, DECIMAL
   rules (`+ -` keep the larger scale, `*` adds scales, `/` at least 6, half away from zero), the
   three-valued logic table, comparisons, `||`, bitwise ops, `**`, LIKE with ESCAPE, CAST per the
   table, IS [NOT] DISTINCT FROM, CASE, BETWEEN, IN lists. Golden tests: a new
   `tests/expressions/*.test` (`SELECT expr` in, value and type out) suit the user's review style.
3. **Binder**: resolve names (tables, columns, aliases, `t.*`), type-check, apply implicit numeric
   widening only (`SMALLINT → INTEGER → BIGINT → DECIMAL → DOUBLE`, `REAL → DOUBLE`), and produce a
   bound tree. Keep diagnostics pointing at source spans: the syntax tree has them, and
   `RenderDiagnostic` already formats them. This is a good place for the interner and for CRTP
   (e.g. a `BoundVisitor<Derived>`).
4. **Logical plan and executor**: Scan (`TableStore::ReadRowGroup` gives batches per row group:
   use it as the vectorized source, and push projections down so column layouts read fewer
   columns), Filter, Project, Join (nested loop first, then hash), Aggregate (hash), Sort, Limit,
   Distinct, set operations, Values. Design a `ColumnVector` (typed buffers + null bitmap,
   ~2,048 rows to match row groups) rather than passing `std::vector<Value>` around. Use
   LLVM-style `Kind` tags for plan nodes, like the AST.
5. **Rule-based optimizer**: constant folding, predicate pushdown, projection pushdown (the payoff
   of layout maps), and `EXPLAIN` output (golden-tested).
6. **DML**: INSERT (column lists, DEFAULT via `default_sql`, multiple rows, INSERT … SELECT,
   RETURNING), UPDATE and DELETE. Beware the **Halloween problem**: updates append new rows, so
   collect the target row IDs (or bound the scan to the rows that existed when it started) before
   changing anything. TRUNCATE → `Table::Truncate`.
7. **Constraints**: a new system table (e.g. `mapsql_constraints`) through the same catalog code;
   PRIMARY KEY and UNIQUE checked by scanning until indexes (Part 8) make it fast; CHECK by
   evaluating the stored expression; FOREIGN KEY with the referential actions in the grammar.
   ALTER TABLE ADD/DROP/RENAME COLUMN and RENAME TO, updating layouts (section 6).
8. **Shell**: `.mode table|csv|json`, `.read FILE`, `.tables`, `.schema`, NULL display, and
   reading scripts from files.
9. **Differential testing against SQLite**: a generator of random schemas, data and queries in
   the subset where semantics match (STRICT tables, careful with integer division, NULL ordering
   and text ↔ number comparisons), run against MapSQL and SQLite, comparing results as sorted
   multisets unless ORDER BY. The user approved building SQLite for this. The simplest way that
   works on every CI platform is to FetchContent the official amalgamation (`sqlite3.c` from
   sqlite.org, pinned with `URL_HASH`) into a static library that only the test binary links, so
   the core keeps no dependencies. Also add **TLP** metamorphic tests (`p`, `NOT p`, `p IS
   NULL` partitions) and run every generated query in every layout (layout equivalence at the SQL
   level).
10. **sqllogictest** `.test` files for SQL behavior (ROADMAP "Testing"), with a small runner in
    `tests/unit/`.

Update `docs/reference/` as behavior lands (each chapter has a "Status" note to refresh), and add
`ROADMAP.md` status lines when Part 4 is done.

---

## 8. The user's engineering wish list, tracked

| Item | Status |
|---|---|
| Pratt parser | Done: `src/parser/parser.cpp` (binding powers in an enum) |
| Lexer lookahead | Done: `Peek(k)` in the lexer |
| Red-green tree | Done: `src/parser/syntax_tree.h` |
| LLVM-style RTTI | Done: `common/casting.h`; AST views use `classof` |
| Struct tagging | Done: `StrongId<Tag>` |
| Switch instead of if/else | Followed throughout |
| `.h` + `.cpp` | Followed throughout |
| Negative tests | Every error path has one |
| Cache testing | Buffer pool tests, including CLOCK behavior and fault injection |
| Delimiter-based CLI | Done: statements end at `;` as the lexer and parser see it |
| String interning | `common/interner.h` exists and is tested, **not yet used**: use it in the binder |
| CRTP for `unique_ptr` | **Not used yet.** The user means CRTP for hierarchies owned through `std::unique_ptr` (section 2). A natural fit in Part 4: `template <typename Derived, BoundKind K> class BoundExprBase : public BoundExpr` supplying `classof` and a `Clone()` that returns `std::unique_ptr<BoundExpr>` for every bound expression; the same for plan nodes and executor operators. |

---

## 9. Questions to ask the user before Part 4

All answered on 2026-12-24 (section 2):

1. The pending-review decisions: all accepted as written.
2. Shell output: the psql-like table stays the default; `NULL` prints as `NULL`.
3. Row IDs: UPDATE may give rows new IDs.
4. (Added at the check-in) The default NULL order: `NULL` sorts as the smallest value.

(Answered earlier: CRTP means CRTP for `unique_ptr` hierarchies; building SQLite for tests is
approved; the Part 1–3 branches may be pushed.)

---

## 10. Memory

The agent memory for this project
(`~/.claude/projects/-home-archuserbtw-Github-Projects-Custom-SQL-Journey/memory/`) holds the
goals, the user profile, the work split and the `documentation/` rule. It is loaded
automatically, but this file is the complete reference: if they ever disagree, trust the
repository and ask the user.
