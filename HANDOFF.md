# Handoff: MapSQL v2, Part 4 in progress

This guide is for an agent resuming **Part 4 (the query engine)** with no memory of earlier work. It
ends with notes for Parts 5–11. Read it in full before touching code: it covers who you work with
and how, what exists, how it fits together, how to build and test it, the engine's design so far,
exactly where Part 4 stopped, and what comes next.

Written 2026-12-24 and updated 2026-12-25, during the second Part 4 session (branch `v2/part_4`).

---

## 0. First steps

1. `git switch v2/part_4` and read this whole file. **`v2/part_4` exists only on this machine**:
   the user hasn't agreed to push it yet, so ask before pushing it (section 1).
2. Build and test: `cmake --preset dev && cmake --build --preset dev && ctest --preset dev`
   (720 tests; the first configure downloads GoogleTest and SQLite). Run `tools/verify.sh` before
   every commit.
3. The check-in with the user is done (their answers are in section 2). Their instruction for this
   phase: **focus on completing Part 4, then update this file for Parts 5 onward**. Don't reopen
   the decisions in section 2; build.
4. Queries, data changes, the optimizer and the SQLite differential test work (section 7.1).
   Continue at **section 7.3**: constraints and schema changes, views, the shell, the docs.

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
- **Pushing**: `v2/part_1`, `v2/part_2` and `v2/part_3` are on GitHub (`origin`); pushing CI fixes
  to them is fine. Ask before pushing a new branch such as `v2/part_4`, and never open pull
  requests or change `main` unless asked. (On 2026-12-24 the user approved one change to `main`: a
  stub `.github/workflows/ci.yml`, see section 3.) Each part branches from the previous one.
- The user's email is for identifying them only (e.g. git authorship). Never put it in requests to
  outside services.
- Commit messages: a short imperative subject, a body explaining what and why, then exactly:

  ```
  Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>
  Claude-Session: https://claude.ai/code/session_01SSagNZzjNU7jgFUVqGxS2j
  ```

  (If a newer system reminder gives different attribution lines, follow the reminder.)

### How the work is split

**Claude builds and writes the tests; the user reviews the tests**, which act as the spec. So:

- Keep tests readable and declarative where possible: golden files over C++ assertions, one
  behavior per test, test names that read as sentences. Table-style C++ tests (one `EXPECT_EQ` per
  example, printing values as `TYPE value`) work well for low-level functions; see
  `tests/unit/types/number_test.cpp`.
- Every error path gets a negative test with its exact message.
- Decisions the user hasn't reviewed go into a **"Decisions pending review"** table at the end of
  the relevant doc chapter (with the alternatives and the reason). Don't silently change an
  accepted decision; propose changes.

---

## 2. Decisions

### Accepted by the user

| Topic | Decision |
|---|---|
| Name | MapSQL. Namespace `mapsql`, C prefix `mapsql_`, shell `mapsql`, server `mapsqld`. PyPI, crates.io names free; npm `mapsql` is an empty 2018 placeholder (use a scope such as `@mapsql/…`). |
| Deployment | Embedded and client–server, both from the start (one C API; URIs `file:…` or `mapsql://user@host:port/db`). |
| Language | Standard SQL plus a scripting layer (variables, IF, WHILE, FOR, functions, procedures). |
| Layout JSON | Physical layout only. Columns, types and constraints stay in SQL. The JSON is validated and copied into the catalog, so the database file is self-contained. |
| Lexical structure | `docs/reference/lexical-structure.md` in full, including: `^` is bitwise XOR and `**` is power (Python style, with a `POWER()` function too). |
| CRTP | "CRTP (for uptr)" means the Curiously Recurring Template Pattern for class hierarchies owned through `std::unique_ptr`: a CRTP base gives each derived class its boilerplate, such as a `Clone()` returning `std::unique_ptr` and the `Kind` behind `classof`. Now used for bound expressions and plan nodes (section 4.4). |
| SQLite in tests | Approved: the test build may build SQLite for differential testing. The core library stays dependency-free. |
| CI | `.github/workflows/ci.yml` runs on every pushed branch and on pull requests: Linux GCC (Debug, ASan), Linux Clang (ASan), macOS and Windows MSVC. |
| Engineering wish list | Pratt parser, CRTP, lexer lookahead, cache testing, negative tests, a delimiter-based CLI, `switch` over if/else chains, `.h` + `.cpp`, string interning, red-green tree, struct tagging, LLVM-style RTTI. Status in section 8. |

### Accepted at the Part 4 check-in (2026-12-24)

The user accepted, as written, every decision Parts 1–3 made without a review stop; each chapter's
"Decisions" table lists them (expressions, types, statements, layouts, storage, plus the parser's
200-level nesting limit and the error codes). They also chose:

| Topic | Decision |
|---|---|
| Shell output | A psql-style table by default, plus `.mode csv\|json`. `NULL` prints as `NULL`, changeable with `.nullvalue TEXT`. |
| Row IDs | An UPDATE gives the row a new ID (delete + append), and IDs never appear in SQL, so stable IDs can come later without changing any query (`docs/internals/storage.md`). |
| NULL order | `NULL` sorts as the smallest value: first ascending, last descending, as in SQLite. `NULLS FIRST`/`NULLS LAST` override it (`docs/reference/types.md`). |

### Pending review (made in Part 4)

Every decision Part 4 made without a review stop is in a **"Decisions pending review" table at the
end of its chapter**: `docs/reference/types.md` (number printing, negative zero, text-to-number
casts, the NULL type, DECIMAL result types, exact comparisons, CAST(BOOLEAN AS TEXT), shifts,
`**`, float division by zero, LIKE escapes, what AND/OR/CASE/IN evaluate, nullif's type,
compensated float sums) and `docs/reference/statements.md` (INTERSECT/EXCEPT ALL, select-item
names, GROUP BY/ORDER BY by alias and position, LIMIT NULL, USING columns in `*`, INSERT/UPDATE
value conversions, all-or-nothing changes). Add new ones there; at the end of Part 4 ask the user
to review them all (section 9).

Not yet written up anywhere (put them in the functions chapter, step 12): `lower`/`upper` change
ASCII only; `substr` follows the SQL standard for starts below 1 and rejects negative lengths;
`trim` removes spaces or the characters of its second argument; `round(x, d)` needs a constant `d`;
`round` on DOUBLE rounds the shortest decimal text; `length` counts characters (bytes for BLOB);
aggregate result types (count BIGINT; sum of integers BIGINT, of DECIMAL(p, s) DECIMAL(18, s), of
floats DOUBLE; avg of DECIMAL(p, s) DECIMAL(18, max(s, 6)), otherwise DOUBLE; min/max keep the
type).

## 3. What exists

| Part | Branch | State |
|---|---|---|
| 1. Foundations and parser | `v2/part_1` | Done |
| 2. Storage v2 | `v2/part_2` | Done |
| 3. Layout maps and catalog | `v2/part_3` | Done; CI green on all five platforms |
| 4. Query engine | `v2/part_4` (local, from `v2/part_3`) | **In progress**: queries, DML, optimizer and the SQLite criterion done; constraints, views, ALTER, shell and docs left |
| 5–11 | | See `ROADMAP.md` and section 10 |

**720 tests** pass on `v2/part_4` with no warnings in Debug (`-Werror`), ASan + UBSan (GCC and
Clang) and Release.

**CI works.** The workflow was never started by pushes until a copy of it existed on the default
branch: GitHub created no Actions check suite at all for pushes to the v2 branches. With the
user's approval, `main` got a stub `.github/workflows/ci.yml` (commit `2ae80b24`, `workflow_dispatch`
only, so nothing runs on `main` by itself). Since then pushes to v2 branches start the real
workflow from the branch's own `ci.yml`, and `gh workflow run ci.yml --ref <branch>` starts it by
hand. The first runs found and fixed three portability bugs on `v2/part_3`: Apple's libc++ has no
floating-point `std::from_chars` (now `common/float_text.h`), MSVC's old preprocessor mangled raw
strings in macro arguments (now `/Zc:preprocessor`), and Windows can't delete an open file (a test
fix). `v2/part_3` is green on Linux GCC, Linux GCC and Clang with sanitizers, macOS and MSVC.
`v2/part_4` has never been through CI (it isn't pushed).

### Repository map

```
CMakeLists.txt, CMakePresets.json   presets: dev, release, asan, asan-clang, fuzz (Clang)
cmake/MapsqlOptions.cmake           warnings, no-RTTI, sanitizers, fuzzer flags (per target)
ROADMAP.md                          the plan, decisions, and per-part status
HANDOFF.md                          this file
docs/
  index.md                          docs home
  reference/lexical-structure.md    tokens
  reference/expressions.md          precedence and expression forms
  reference/types.md                types, NULL, conversions, operators (+ Part 4 pending review)
  reference/statements.md           full grammar incl. scripting
  reference/layouts.md              layout maps (its JSON examples are tested)
  internals/storage.md              byte-level file format
  layout.schema.json                JSON Schema for layout maps
documentation/                      THE USER'S BOOK: never edit
src/
  common/   status.h (Status with an optional SourceSpan, Result<T>, ErrorCode, macros)
            strong_id.h   casting.h (isa/cast/dyn_cast)   arena.h   interner.h   utf8.h
            source_text.h (SourceSpan, LineIndex)   diagnostic.h (RenderDiagnostic)   crc32c.h
            endian.h   json.h   version.h
            float_text.h (ParseFloatText: strtod without the locale's decimal point)
            checked_math.h (CheckedAdd/Subtract/Multiply/Negate on int64)
            sql_text.h (QuoteSqlString, TextForMessage)   uint128.h (portable UInt128)
  parser/   token_kinds.def, token.h, lexer.h      lossless lexer with trivia tokens
            node_kinds.def, syntax_tree.h           red-green tree, GreenBuilder, DumpTree
            parser.h                                ParseScript, ParseExpression (Pratt + RD)
            ast.h                                   typed views over syntax nodes, Parenthesize()
  types/    type.h (TypeId, LogicalType)   value.h (Value)
            number.h (literals, CAST from text, numeric conversions, PowerOf, RoundFloat,
                      FormatDecimal/FormatDouble)
            datetime.h (civil dates, Format*/Parse* for DATE, TIME, TIMESTAMP)
  storage/  file.h   page.h   page_file.h   buffer_pool.h   pager.h   slotted_page.h
            overflow.h   value_codec.h   record.h
  layout/   layout.h (Layout, ParseLayout, BuiltInLayout, LayoutToJson)
  table/    column_page.h   table_store.h (TableStore, RowId, RowBatch)
  catalog/  database.h (Database, Table, TableSchema, ColumnSchema)
  binder/   bound_expr.h (bound expressions, CRTP)   type_rules.h (widening, operator types)
            expression_binder.h (ExpressionBinder, ExpressionScope, MakeBinary, ImplicitCast)
            binder.h (Binder: queries, INSERT, UPDATE, DELETE → plans)
  planner/  logical_plan.h (plan nodes, CRTP, ExplainPlan)   optimizer.h (Optimize)
  execution/ vector.h (Vector, DataChunk, Selection, AppendKey, CompareRows)
            cast.h (CanCast, CastVector, CastValue)   functions.h (scalar functions, aggregates)
            expression_executor.h (ExpressionEvaluator, ExecutionContext, EvaluateConstant)
            executor.h (physical operators, RunPlan)
  engine/   session.h (Session, StatementResult): runs every statement Part 4 supports
tools/cli/  shell.h/.cpp (RunShell, testable), main.cpp (`mapsql [FILE] [-c TEXT]`)
tools/verify.sh                     format check + 4 build configurations; run before every commit
tests/
  CMakeLists.txt                    one binary, mapsql_unit_tests; GoogleTest 1.17.0 via FetchContent
  support/   expect_assert.h   random.h (TestSeed, TestScale)   golden.h (case files)
             tree_checks.h   bytes.h   fault_injecting_file.h   random_values.h
  lexer/*.test, parser/*.test       golden cases (format in their README.md)
  expressions/*.test                one expression per line → `TYPE value` (README.md)
  sql/*.test                        sqllogictest files, each run once per layout (README.md)
  unit/differential/                the SQLite differential test (SQLite built for tests only)
  unit/<module>/*_test.cpp          mirrors src/
  fuzz/                             parser and JSON fuzzers, dictionaries
```

---

## 4. How it fits together

```
SQL text ──Lex──▶ tokens ──ParseScript──▶ SyntaxTree (red-green) ──ast:: views──▶ Session::Execute
                                                                                     │
       Part 4: Binder ──▶ LogicalPlan ──▶ Optimizer ──▶ Executor (vectorized operators)
                                                                                     │
              Database ── catalog (system tables mapsql_tables, mapsql_columns)
                 │
               Table ── TableStore ── row groups ── blocks: row-format (RecordFormat in SlottedPages)
                 │                                      or column-format (ColumnPage mini-pages)
                 ▼
               Pager ── BufferPool (CLOCK, guards) ── PageFile (CRC-32C) ── File (OS or memory)
```

### 4.1 Parser (Part 1)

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
  `Assignment`, `DeleteStmt`, `SetLayout`, `DropTableStmt`, `AlterTableStmt` and `ShowStmt`.
  **Missing views the binder will need** (add them in `ast.h`/`ast.cpp` with `MAPSQL_AST_VIEW`):
  the FROM-clause nodes (`TableRef`, `SubqueryRef`, `Join`, `ParenJoin`, `OnClause`,
  `UsingClause`), `SetOperation`, `ValuesCore`/`Row`, `ParenQuery`, `WithClause`/`Cte`,
  `ReturningClause`, `TruncateStmt`, `ExplainStmt`, the constraint nodes and the ALTER actions.
  Dump a tree to see the child layout: `printf '.ast on\nSELECT 1 + 2;\n' | build/dev/tools/cli/mapsql`.
- `ast::Name::Value()` folds unquoted names to lower case and unquotes quoted ones. Literal text is
  raw (`'it''s'`); `UnquoteString`/`DecodeBlob` in `token.h` decode. Numbers go through
  `NumericLiteral(text, negative)` (section 4.4). A minus before a number is a separate
  `prefix-expr` node: the binder folds it (pass `negative = true`), which is how
  `-9223372036854775808` fits.
- `ast::Parenthesize(node)` prints an expression fully parenthesized.

### 4.2 Storage (Part 2)

- `Pager::Create(file, {page_size, cache_pages})` / `Pager::Open(file, options)`. `Allocate(type)`
  returns a `WriteGuard` (zeroed page with its type set); `Free(id)`; `Read(id[, expected_type])`
  and `Write(id[, expected_type])` return guards; `Root(slot)`/`SetRoot(slot, id)` are 16 header
  slots (the catalog uses 0 and 1); `Flush()` writes dirty pages, syncs, writes the header, syncs.
- Guards pin pages. One `WriteGuard` or many `ReadGuard`s per page, enforced by `assert` (MapSQL
  is single-threaded until Part 9). Keep few pages pinned: a pinned-out pool returns
  `kResourceExhausted`.
- Bad page IDs, checksums, types or inconsistent structures are `kCorruption` with messages
  starting "the database file is damaged: …". Asserts are only for MapSQL bugs.
- `RecordFormat`, `SlottedPage`, overflow chains and `value_codec.h` are building blocks;
  `docs/internals/storage.md` has every byte layout.
- `LogicalType::FromSql(name, args)` and `LogicalType::Parse(ToString())`; `Value` is a single
  value (NULL-able, with its type); `IsStorableAs(value, column_type)` is the storage type check.
- **No WAL, no locking, no atomicity** until Part 9.

### 4.3 Layouts, tables and the catalog (Part 3)

- `ParseLayout(json, column_names)` → `Layout{kind, row_group_size, groups, encodings}`.
  `BuiltInLayout("column", n)`, `RowLayout(n)`, `LayoutToJsonText(layout, names, pretty)`.
- `TableStore`: `Append(row) → RowId`, `Delete(id)`, `IsLive(id)`, `Get(id, columns, out)`,
  `ReadRowGroup(index, columns, RowBatch&)` (live row IDs plus one `std::vector<Value>` per
  requested column: **the scan operator's source**, one row group per batch), `Scan`, `Truncate`,
  `Drop`, `RowGroupCount()`. `RowId = row_group × row_group_size + position`.
- `Database::Create/Open/OpenPath/InMemory`; `CreateTable(TableSchema, Layout)`, `DropTable`,
  `FindTable`, `Tables()`, `ChangeLayout` (rewrites; **row IDs change**), `LayoutJson`, `Flush()`.
- `Table`: `Columns()`, `FindColumn(name)`, `CheckRow(row)` (count, type, NOT NULL, VARCHAR
  length, DECIMAL precision; never converts), `Insert`, `Delete`, `Update` (**returns a new
  RowId**), `Get`, `Scan`, `Truncate`, `RowCount()`, `Store()`.
- `ColumnSchema{name, type, not_null, default_sql}`: `default_sql` is the DEFAULT expression's SQL
  text; parse it with `ParseExpression` and bind it when inserting.
- `Session(database).Execute(statement)` runs CREATE TABLE, DROP TABLE, ALTER TABLE … SET LAYOUT
  and SHOW; everything else returns `kNotSupported` naming its part (`NotSupported()` in
  `session.cpp`). It flushes after each statement that changes something. `Session::Run(sql)`
  parses and runs a script.
- The shell prints `StatementResult` rows as aligned tables and `text` as is; errors go to stderr
  as `error: …`, syntax errors rustc-style with the source line.

### 4.4 The query engine (Part 4)

A statement flows: `Session::Execute` → `Binder` (names, types) → `Optimize` → `RunPlan`
(operators) → `StatementResult` (typed `Value` rows, a changed-row count, text).

- **Numbers and dates**: `types/number.h` reads, converts and writes numbers (literals, CAST from
  text, conversions with rounding and range errors, `DivideDecimal`, `OutOfRangeError`);
  `types/datetime.h` dates and times.
- **Batches** (`execution/vector.h`): a `Vector` is one column (NULL flags plus int64, double or
  string storage by `PhysicalOf(type)`; accessors assert the physical type); a `DataChunk` is a
  batch; a `Selection` the rows an operation computes. Rows outside it are unspecified.
- **Bound expressions** (`binder/bound_expr.h`): CRTP classes (`BoundExprNode<Derived, Kind>`
  supplies `classof` and `Clone()`). Column references are `ColumnBinding`s (table index, column)
  with a depth for correlated references.
- **Expression binder** (`binder/expression_binder.h`): literals (a minus folds into a number),
  operators through `type_rules.h` with implicit `BoundCast`s, CAST, CASE, BETWEEN, IN, LIKE, IS,
  functions, aggregates; rewrites BETWEEN, simple CASE, coalesce, nullif and typeof. Names and
  subqueries go through `ExpressionScope`. Errors carry spans.
- **Evaluator** (`execution/expression_executor.h`): a node tree per expression; AND/OR/CASE/IN
  evaluate parts only for the rows that reach them; exact DECIMAL arithmetic (128-bit products,
  long division); LIKE with a compiled-pattern cache; subqueries through `ExecutionContext`
  (uncorrelated run once; correlated once per row, with the row pushed as an `OuterRow`).
- **Query binder** (`binder/binder.h`): `QueryScope` per SELECT; names search the FROM entries,
  then enclosing queries (depth + 1 per subquery level; derived tables skip their siblings).
  Correlation is tracked per subquery level (`QueryBinder::MarkCorrelated`). FROM → WHERE →
  Aggregate (GROUP BY items and aggregates become columns, deduplicated with `Equals`; correlated
  subqueries' references are rewritten too) → HAVING → Project (with hidden ORDER BY columns) →
  DISTINCT → Sort → Limit. CTEs and derived tables are wrapped in a Project with a fresh table
  index. INSERT/UPDATE/DELETE bind to `InsertPlan`/`UpdatePlan`/`DeletePlan` (UPDATE and DELETE
  scan `[rowid, columns…]`), with RETURNING as a Project on top.
- **Optimizer** (`planner/optimizer.h`): constant folding (only when it succeeds), predicate
  pushdown (projections, sorts, DISTINCT, group columns below aggregates, join sides as the join
  kind allows, scans), cross → inner joins, projection pushdown into scans. `UsedBindings` counts
  correlated subqueries' references to the outer row.
- **Executor** (`execution/executor.h`): scan (one row group per batch, pushed filters), values,
  single row, filter, project, join (hash join on equi-keys with the same key encoding, otherwise
  nested loop; every join kind), hash aggregate (DISTINCT aggregates, compensated float sums),
  sort, limit, distinct, set operations, and `ChangeOperator` for INSERT/UPDATE/DELETE (reads and
  checks every row before changing any: no Halloween problem, no half-applied statement).
- **Session**: queries, INSERT/UPDATE/DELETE with RETURNING ("INSERT 3"), TRUNCATE, EXPLAIN (one
  row per plan node), plus Part 3's statements. `SetDefaultLayout` picks the layout of tables
  created without one (the SQL tests run every file under row, column and pax).
- **Shell**: prints typed rows (NULL as `NULL`), renders errors with spans like syntax errors.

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
  kInvalidArgument, kNotSupported, kInternal, kResourceExhausted. The numbers become ABI in Part 6.
- Messages are plain English sentences in lower case without a final period, quoting SQL with
  backticks: "expected `,` or `)`, found `FROM`", "there is no table orders". User data in
  messages goes through `TextForMessage` (a quoted literal, shortened to 40 characters).
- **No C++ RTTI** (`-fno-rtti` everywhere, GoogleTest included): `Kind` tags with `classof` and
  `isa`/`cast`/`dyn_cast` from `common/casting.h`. Virtual functions are fine.
- Prefer `switch` over if/else chains on enums (the user asked for it).
- Strict warnings with `-Werror` in dev and asan; variables used only in `assert` need
  `[[maybe_unused]]`. `__int128` needs `__extension__ typedef __int128 Int128;` under
  `-Wpedantic`, and only exists on GCC/Clang (tests guard it with `__SIZEOF_INT128__`).
- **Portability rules learned from CI**: no floating-point `std::from_chars` (use
  `ParseFloatText`); integer `from_chars` and floating `to_chars` are fine; don't delete a file
  that is still open; raw strings in macros are fine now (`/Zc:preprocessor`); use
  `common/checked_math.h` and `common/uint128.h` rather than compiler builtins or `__int128`.
- `clang-format` with the repo's `.clang-format` (Allman braces, 100 columns); `verify.sh` checks
  tracked *and untracked* files.
- X-macro `.def` files for token kinds and node kinds; `StrongId<Tag>` for IDs.

### Tests

- One GoogleTest binary; `gtest_discover_tests(... DISCOVERY_MODE PRE_TEST)` so new golden cases
  appear without a rebuild. Unit tests mirror `src/`. Name them `TEST(ThingTest,
  BehaviorAsASentence)`.
- **Golden files** (`tests/lexer/*.test`, `tests/parser/*.test`): cases `=== title [options]`,
  input, `---`, expected output; `tests/support/golden.h` loads them. No automatic update mode yet
  (`MAPSQL_UPDATE_GOLDEN=1` would be welcome).
- **Randomized tests** take `test::TestSeed()` (env `MAPSQL_TEST_SEED`, default 20261224), report
  it with `SCOPED_TRACE(test::DescribeSeed(seed))`, and scale with `test::TestScale()` (env
  `MAPSQL_TEST_SCALE`). Run long campaigns in a release build.
- **Model-based tests** (`PagerModelTest`, `SlottedPageModelTest`, `TableStoreModelTest`) and
  **property tests** (`LayoutEquivalenceTest`) are the patterns to follow.
- **Fault injection**: `tests/support/fault_injecting_file.h`, ready for Part 9.
- **Death tests**: `MAPSQL_EXPECT_ASSERT_FAILURE(stmt)` in a suite whose name ends in `DeathTest`.
- **Mutation checks**: after writing tests for a module, break the code in a few ways (one at a
  time) with a throwaway script (replace → build → run filtered tests → restore; keep it out of the
  repo) and confirm a test fails. In step 1 this found an untested case (`0.` as a literal).
- **Fuzzers** (`cmake --preset fuzz`, Clang): `mapsql_parser_fuzzer`, `mapsql_json_fuzzer`.

### Build and verify

```bash
cmake --preset dev && cmake --build --preset dev && ctest --preset dev
tools/verify.sh                 # before every commit: format + dev, asan, asan-clang, release
tools/verify.sh dev asan        # a subset
```

Verification takes about five minutes.

---

## 6. Known gaps and technical debt

- **Atomicity and durability** (Part 9): no WAL; the buffer pool writes dirty pages on eviction;
  no file locking.
- **Performance is not tuned**: `ReadRowGroup` decodes into `Value`s (a `std::string` per text
  value) before the scan fills Vectors; `Session` flushes (two fsyncs) after every changing
  statement; a `Vector` of strings copies each value.
- **The interner is unused**: `common/interner.h` is meant for the binder's names.
- **Constraints**: only NOT NULL is enforced. PRIMARY KEY, UNIQUE, CHECK and FOREIGN KEY are
  parsed but rejected ("arrive in Part 4").
- **ALTER TABLE**: only SET LAYOUT works; adding or dropping a column must also rewrite the layout.
- **Row IDs change** on update and `ChangeLayout`. Indexes (Part 8) must account for this.
- **No space reclamation** (no vacuum); the file never shrinks.
- **Docs site**: plain Markdown; MkDocs Material and `mike` are planned, not set up.
- The README's shell section still says statements don't run; fix it with the shell work.

---

## 7. Part 4: status and plan

ROADMAP Part 4: binder, logical plans, a rule-based optimizer, a vectorized executor; queries
(joins, GROUP BY/HAVING, aggregates, subqueries, set operations, CASE, LIKE, IN, BETWEEN,
DISTINCT, LIMIT/OFFSET); writes (INSERT with column lists, multiple rows and INSERT … SELECT,
UPDATE, DELETE, TRUNCATE); schema (CREATE/DROP/ALTER TABLE with NOT NULL, DEFAULT, CHECK, UNIQUE,
PRIMARY KEY, FOREIGN KEY); views (`session.cpp` promises them for Part 4); EXPLAIN; the full
shell. **Done when** more than a million random queries show zero differences against SQLite:
**met** on 2026-12-25 (1,000,000 queries, seeds 100–103 at `MAPSQL_TEST_SCALE=1250`, release).

### 7.1 Done

`git log v2/part_3..v2/part_4`: the check-in docs; numbers and dates from text; the groundwork;
then on 2026-12-25:

1. **Evaluate bound expressions over batches** (the evaluator, with unit tests in
   `tests/unit/execution/`). Fixed groundwork bugs: char_length's result type, substr's overflow
   guard.
2. **Bind expressions and specify them with golden tests** (`tests/expressions/`, 13 files).
3. **Run queries and data changes end to end** (query binder, executor, DML, session, shell,
   `tests/sql/` sqllogictest files).
4. **Optimize plans and join on hash keys** (`tests/sql/explain.test`).
5. **Compare random queries with SQLite** (`tests/unit/differential/`). Found: InExpr::Subquery()
   took the operand's subquery (Part 1 bug); float sums now compensated.

Golden files of every kind accept `MAPSQL_UPDATE_GOLDEN=1` (expression, lexer, parser and SQL
tests), which writes actual results into the files: write inputs, generate, then check every
output by hand against the docs before committing. The differential test prints its queries with
`MAPSQL_DIFFERENTIAL_SHOW=1`.

### 7.2 Known limits of what's built

- Constraints: only NOT NULL. PRIMARY KEY, UNIQUE, CHECK and FOREIGN KEY parse but are rejected.
- No views, no ALTER TABLE beyond SET LAYOUT, no WITH RECURSIVE (an error says so).
- Correlated subqueries rebuild their operators for every outer row (slow on big inputs, fine for
  now); the join reads its right side into memory; sort and aggregate materialize.
- The shell has no `.mode`, `.nullvalue`, `.read`, `.tables` or `.schema` yet.
- A ctest quirk: `gtest_discover_tests` only re-lists tests when the test binary changes, so a new
  `.test` file shows up in ctest after the next rebuild (the binary itself always runs them all).

### 7.3 Next steps, in order

Commit each step with its tests; run `verify.sh` before each commit.

1. **Constraints.** A third system table, `mapsql_constraints`, through the same catalog code (root
   slot 2; create it when an older file doesn't have it): PRIMARY KEY (implies NOT NULL), UNIQUE
   (NULLs don't collide), CHECK (stored SQL, bound like DEFAULT, evaluated per row; NULL passes),
   FOREIGN KEY with RESTRICT/NO ACTION/CASCADE/SET NULL/SET DEFAULT. Until indexes (Part 8), check
   uniqueness by building a hash set of `AppendKey` encodings per statement. The natural place is
   `ChangeOperator::Init`, which already sees every new row before writing: check the final state
   (existing rows minus deleted plus new). Error code kConstraintViolation. SQL tests for each.
2. **Schema changes and views.** ALTER TABLE ADD/DROP/RENAME COLUMN, RENAME TO, ALTER COLUMN …
   (adding or dropping a column rewrites the table with an adjusted layout; `Database` needs the
   operations). `CREATE VIEW` stores the query text (a system table, or a `kind` column), bound on
   use as a derived table (the binder's `Rename` wraps it); DROP VIEW. Update the "arrive in Part 4"
   messages in `session.cpp` and their tests.
3. **Shell**: `.mode table|csv|json`, `.nullvalue TEXT`, `.read FILE`, `.tables`, `.schema`;
   update the README's shell section (it still says statements don't run).
4. **Differential testing, round two**: extend the generator to DML (INSERT … SELECT, UPDATE,
   DELETE, compared by the resulting tables), more functions and expressions; run another million.
5. **Docs and status**: a functions chapter (`docs/reference/functions.md`, with the decisions
   listed in section 2), the types and statements chapters' Status notes, ROADMAP status lines,
   and this file for Part 5. Then the review stop (section 9).

## 8. The user's engineering wish list, tracked

| Item | Status |
|---|---|
| Pratt parser | Done: `src/parser/parser.cpp` |
| Lexer lookahead | Done: `Peek(k)` in the lexer |
| Red-green tree | Done: `src/parser/syntax_tree.h` |
| LLVM-style RTTI | Done: `common/casting.h`; AST views, bound expressions and plan nodes use `classof` |
| Struct tagging | Done: `StrongId<Tag>` |
| Switch instead of if/else | Followed throughout |
| `.h` + `.cpp` | Followed throughout |
| Negative tests | Every error path has one |
| Cache testing | Buffer pool tests, including CLOCK behavior and fault injection |
| Delimiter-based CLI | Done: statements end at `;` as the lexer and parser see it |
| String interning | `common/interner.h` exists and is tested, **not yet used**: use it in the binder |
| CRTP for `unique_ptr` | **In use**: `BoundExprNode<Derived, Kind>` and `PlanNode<Derived, Kind>` supply `classof` and a `Clone()` returning `std::unique_ptr` (section 4.4). Physical operators can follow the same pattern. |

---

## 9. Reviews for the user

- At the end of Part 4, list every "Decisions pending review" entry (the tables at the end of the
  types and statements chapters, and the functions chapter once written) and ask the user to
  review them, along with `tests/expressions/`, `tests/sql/` and the differential test.
- Ask before pushing `v2/part_4` (it needs CI on macOS and MSVC before Part 4 can be called done).
- No questions are open otherwise.

---

## 10. Parts 5–11: notes for later

The ROADMAP has the goals and "done when" criteria; these notes add what this codebase means for
each part. Revise them as Part 4 settles the engine's shape.

- **Part 5, scripting runtime.** Variables (`LET`/`SET`) need a bound expression kind for a
  variable and a scope stack the binder consults after columns. IF/WHILE/FOR/BREAK/CONTINUE/
  RETURN/RAISE/TRY run statements through the Session; `FOR x IN (query)` binds `x` as a row
  whose fields are `x.column`. Functions and procedures: store their SQL text in the catalog (a
  system table), bind on call, guard recursion depth; a user function call is a `BoundFunction`-
  like node whose kernel runs the body per row. TRY/CATCH needs error codes and messages visible
  to SQL (functions to inspect the error, as `statements.md` promises). Tests: script golden
  files with their error cases.
- **Part 6, C API, wire protocol and server.** Model the API on SQLite's (open, prepare, bind,
  step, column, finalize, errcode, errmsg, and an error offset from `Status::Span`).
  `ErrorCode` numbers become ABI then: freeze them. Prepared statements need a bound parameter
  kind (`?`, `?3`, `:name` already lex) whose value comes from the statement at execution; keep
  that in mind when the binder takes shape in Part 4. One URI picks embedded (`file:`) or network
  (`mapsql://`); the wire protocol can be simple length-prefixed messages. Authentication needs a
  password hash written without dependencies (PBKDF2-HMAC-SHA256 is the easiest to write
  correctly). The amalgamation build (one `.c`/`.cpp` file) lets the bindings compile MapSQL
  without CMake. Done when one C test suite passes in both modes.
- **Part 7, bindings.** C (the header) and C++ (RAII); Python (DB-API 2.0), most simply over the
  shared library with `ctypes`; JavaScript through plain Node-API in C; Rust as a `-sys` crate
  plus a safe crate; Go as a `database/sql` driver over cgo. One shared example suite and a guide
  per language. Check package names again before publishing.
- **Part 8, indexes.** B+tree pages through the pager, hash indexes, and zone maps (per row group
  min/max: row groups already exist). Indexes declared in layout JSON or with `CREATE INDEX`;
  index selection in the optimizer; constraints through indexes, replacing Part 4's per-statement
  hash sets. Because an UPDATE gives a row a new ID, every update deletes and re-inserts index
  entries, and `ChangeLayout` rebuilds indexes. Done when results match with and without indexes.
- **Part 9, ACID transactions.** Page-level write-ahead log with commit frames, checkpoints and
  recovery (SQLite's WAL design is the model), one writer with snapshot readers, file locking
  (`fcntl` on POSIX, `LockFileEx` on Windows), BEGIN/COMMIT/ROLLBACK/SAVEPOINT. The Session's
  flush after each statement becomes an autocommit. `TableStore`'s "refuse changes after a
  half-done append" goes away once a failed statement rolls back. Crash tests with
  `tests/support/fault_injecting_file.h` at every I/O point.
- **Part 10, access control.** Users and roles in the catalog; GRANT/REVOKE on databases, tables
  and columns; privilege checks in the binder, where every table and column is resolved anyway.
  Real security only in server mode.
- **Part 11, hardening and v2.0.** Long fuzzing (add a fuzzer that runs statements, not just the
  parser) and differential campaigns, benchmarks across layouts, the docs site (MkDocs Material
  with `mike`, keeping v1's site), and packages.

---

## 11. Memory

The agent memory for this project
(`~/.claude/projects/-home-archuserbtw-Github-Projects-Custom-SQL-Journey/memory/`) holds the
goals, the user profile, the work split, the `documentation/` rule and the current status. It is
loaded automatically, but this file is the complete reference: if they ever disagree, trust the
repository and ask the user.
