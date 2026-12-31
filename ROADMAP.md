# MapSQL v2 Roadmap

MapSQL is version 2 of Custom SQL Journey. v1 (`bsql`) was a learning engine. v2 aims to be a database people can actually use, with one distinctive feature: **each table's physical storage is mapped by a JSON file**, while queries stay plain SQL.

The work happens in parts, one branch each (`v2/part_1`, `v2/part_2`, …), like v1's phases. A part is finished when its tests have been reviewed and its "done when" criteria are met.

## Decisions

| Topic | Decision |
|---|---|
| Name | **MapSQL**: SQL features plus the freedom to *map* the memory layout. Namespace `mapsql`, C prefix `mapsql_`, shell `mapsql`, server `mapsqld`. |
| Deployment | **Embedded and client–server, both from the start.** One C API opens `file:shop.db` in-process or `mapsql://user@host:port/shop` over the network, so every binding gets both modes from a single wrapper. |
| Language | **Standard SQL plus a scripting layer** (variables, `IF`, `WHILE`, `FOR … IN (query)`, functions and procedures), plus the layout extension. |
| Layout JSON | **Physical layout only.** Columns, types and constraints stay in SQL DDL, and the JSON describes storage. It is validated against the schema and copied into the catalog, so a database file is self-contained. |
| C++ standard | C++20, so bindings that compile from source (cgo, cargo, pip) work with common distro compilers. |
| Dependencies | None in the core library. Tests use GoogleTest; the shell may use a line-editing library. |
| RTTI | LLVM style: `Kind` tags and `classof` behind `isa`/`cast`/`dyn_cast`. Everything builds with `-fno-rtti`. |
| Execution | Vectorized Volcano: `Init`/`Next` as in v1, but each `Next` returns a batch of column vectors. |
| Isolation | One writer plus snapshot readers, which is serializable. Until Part 9 the server runs requests one at a time. MVCC is a stretch goal. |
| Process | Claude implements each part and writes its tests. Awwab reviews the tests, which act as the spec. |

**Why the layout JSON isn't a live file re-read on every open.** Both designs put the same bytes on disk, so query speed is identical; the speed comes from the layout chosen. A live file would also cost a parse and a validation on every open. Editing it could leave the map out of sync with the stored data, because changing a layout always means rewriting the table. `ALTER TABLE … SET LAYOUT` does that rewrite explicitly.

**Name availability (checked 2026-12-24).**
- PyPI: `mapsql` is free.
- npm: `mapsql` is an unpublished placeholder from 2018 with no versions. The fallback is a scoped name such as `@mapsql/…`.
- crates.io: `mapsql` is free.
- Go modules: no conflict possible, since they are named by repository path.

## Layout maps

Every layout is a set of **column groups** aligned by row id:

- `row`: one group holding every column. Best for reading and writing whole rows.
- `column`: one group per column. Best for scans and aggregates over a few columns.
- `hybrid`: any split you choose.
- `pax`: the groups sit side by side as mini-pages inside each page.

Because every layout is read through the same interface, one test covers them all: the same workload must give identical results on every layout.

```sql
CREATE TABLE orders (id BIGINT PRIMARY KEY, customer_id BIGINT,
                     status TEXT, amount DOUBLE, note TEXT)
  WITH LAYOUT 'layouts/orders.json';      -- or simply: USING COLUMN
SHOW LAYOUT orders;                        -- prints the effective JSON
ALTER TABLE orders SET LAYOUT 'v2.json';   -- rewrites the table's data
```

```json
{
  "layout": "hybrid",
  "row_group_size": 2048,
  "groups": [
    { "columns": ["id", "customer_id", "status"] },
    { "columns": ["amount"], "format": "column" },
    { "columns": ["note"], "format": "column" }
  ],
  "encodings": { "note": "dict" }
}
```

[Layout maps](docs/reference/layouts.md) defines the format, and [`docs/layout.schema.json`](docs/layout.schema.json) lets editors validate and complete layout files, indexes included (Part 8). Stretch options: clustered (index-organized) tables, partial and expression indexes, and RLE and bit-packed encodings.

## Architecture

```
 clients    C · C++ · Python · JS/TS · Rust · Go bindings   ·   mapsql shell   ·   mapsqld server
                └──────────── C API: file:… (embedded) or mapsql://… (network) ────────────┘
 frontend   lexer (lookahead, trivia, spans) → recursive descent + Pratt parser → red-green tree → AST
 semantics  binder (names, types, privileges) → logical plan → optimizer (pushdowns, index choice)
 execution  vectorized operators: scan · filter · project · join · aggregate · sort · DML · scripts
 access     layout maps → column groups (row / column / hybrid / PAX) · B+tree, hash, zone maps
 txn        write-ahead log · commit / rollback / savepoint · crash recovery · locking
 storage    buffer pool (pin counts, RAII guards) · pager (free list, checksums) · file layer
```

## Parts

The order after Part 4 can change.

### Part 1: Foundations and parser front-end (`v2/part_1`)
- Build system: CMake targets for the library, shell and tests; `dev`/`release`/`asan` presets; CI on Linux, macOS and Windows.
- Core utilities: `Status`/`Result<T>`, a string interner (`Symbol`), `isa`/`cast`/`dyn_cast`, typed IDs (`PageId`, `FrameId`, …) and an arena allocator.
- Language spec v0: lexical rules, types, NULL semantics, operator precedence, and the full grammar including scripting statements.
- Lexer with lookahead, comments and exact source positions.
- Recursive-descent parser for statements and Pratt parser for expressions, building a red-green tree with error recovery; typed AST views on top.
- rustc-style diagnostics that point at the exact source span.
- Delimiter-based shell skeleton (a statement ends at `;` outside strings and comments) with an `.ast` command.
- *Done when:* the whole grammar parses, golden and negative tests pass, and the parser fuzzer runs clean under ASan.

### Part 2: Storage v2
- File layer with fault-injection hooks.
- Pager with a file header, a free-page list and checksums.
- Buffer pool with pin counts, RAII page guards and eviction tests.
- Slotted pages with variable-length records and null bitmaps.
- Overflow pages for large values, and serialization for every type.
- *Done when:* buffer-pool tests and model-based random tests (millions of operations against a simple reference) pass.

### Part 3: Layout maps and catalog v2
- Strict JSON parser, layout validator and the published JSON Schema.
- Column-group storage covering all four layouts.
- Catalog stored as system tables inside the database file.
- `WITH LAYOUT`, `SHOW LAYOUT` and `ALTER TABLE … SET LAYOUT`.
- *Done when:* the same data reads back identically in every layout, and `SHOW LAYOUT` round-trips.

### Part 4: Query engine
- Binder, logical plans, rule-based optimizer (constant folding, predicate and projection pushdown) and vectorized executor.
- Queries: joins, `GROUP BY`/`HAVING`, aggregates, subqueries, set operations, `CASE`, `LIKE`, `IN`, `BETWEEN`, `DISTINCT`, `LIMIT`/`OFFSET`.
- Writes: `INSERT` (column lists, multiple rows, `INSERT … SELECT`), `UPDATE` with expressions, `DELETE`, `TRUNCATE`.
- Schema: `CREATE`/`DROP`/`ALTER TABLE`, plus `NOT NULL`, `DEFAULT`, `CHECK`, `UNIQUE`, `PRIMARY KEY` and `FOREIGN KEY`.
- Full shell: dot-commands, table/CSV/JSON output (a psql-style table by default, with `NULL` shown as `NULL` until `.nullvalue` changes it), and scripts from files or stdin.
- *Done when:* more than a million random queries show zero differences against SQLite. This is the first version you can actually use.

### Part 5: Scripting runtime
- Variables, `IF`, `WHILE`, `FOR … IN (query)`, user functions and procedures, and error handling.
- Script files run from the shell.
- *Done when:* the script test suite passes, including its error cases.

### Part 6: C API, wire protocol and server
- C API modeled on SQLite's: open, prepare, bind, step, column, finalize and error codes. One URI picks embedded or network mode.
- Single-file amalgamation build, so bindings can compile MapSQL without CMake.
- Wire protocol, the `mapsqld` daemon, and user/password authentication.
- *Done when:* the same C test suite passes in embedded and server mode.

### Part 7: Language bindings
- C (header and library) and C++ (RAII wrapper).
- Python (DB-API 2.0, PEP 249).
- JavaScript/TypeScript (a Node-API addon for Node, Bun and Deno).
- Rust (a `-sys` crate plus a safe crate).
- Go (a `database/sql` driver).
- A runnable example guide for each language.
- *Done when:* one shared example suite passes in all six languages, in both modes.

### Part 8: Indexes
- B+tree, hash and zone-map indexes.
- Index selection in the optimizer.
- Constraints enforced through indexes.
- Indexes declared in layout JSON or with `CREATE INDEX`.
- *Done when:* results match with and without indexes, and B+tree model tests pass.

### Part 9: ACID transactions
- `BEGIN`, `COMMIT`, `ROLLBACK` and `SAVEPOINT`.
- Page-level write-ahead log with commit frames, checkpoints and crash recovery.
- One writer with snapshot readers, plus file locking.
- *Done when:* a crash injected at every I/O point recovers to exactly the committed transactions.

### Part 10: Access control
- Users and roles; `GRANT` and `REVOKE` on databases, tables and columns; privilege checks in the binder.
- In server mode these are real security. In embedded mode anyone who can read the file can bypass them, unless encryption is added.
- *Done when:* the privilege-matrix tests pass in both modes.

### Part 11: Hardening and v2.0
- Long fuzzing and differential-testing campaigns.
- Benchmarks comparing layouts on transactional and analytical workloads.
- The complete docs site.
- Packages on PyPI, npm, crates.io and Go modules (moved to Part 13).

### Part 12: Closing the gap with SQLite, and where MapSQL wins (`v2/part_12`)
Asked for on 2026-12-26: cut SQLite's lead on single-row work as far as it goes, and find the
cases where MapSQL wins by a wide margin, the layout map's among them. In the order agreed:
- A1: keep each prepared statement's plan between runs. **Done.**
- B1: scan straight into typed vectors; faster filters. **Done** (more possible: a decoder per
  column group, selection vectors instead of gathering).
- A2: reuse the operator tree for one-row statements (allocations are ~40% of a lookup).
  **Done** for scans, VALUES, filters, projections, LIMIT and changes; sorts, joins, aggregates
  and set operations are still built per run.
- B2: answer aggregates over whole row groups from per-group totals (count, sum, min, max).
  **Done** (`mapsql_bench --suite timeseries`: a quarter's count, peak and energy over a million
  events 55× faster than SQLite; 53× in the final run).
- B3: retention deletes that drop whole row groups. **Done** as batched deletes (a bitmap write
  per row group): 2–8× SQLite's rate on the timeseries suite (3.5× in the final run).
- A4: an index applies the equality it finds; counts need no rows. **Done.**
- A5: bulk loading. **Done**: batches (`mapsql_add_batch`/`mapsql_run_batch`, Python's
  `executemany`, C++'s `AddBatch`/`RunBatch`), appends to the B+tree's last leaf, in-order
  splits that keep nodes three quarters full, in-place appends to column pages, one row check
  per row. A million customers: 10.1 s -> 2.6 s (batches; SQLite 0.9 s), 200 MB -> 181 MB.
  Then smaller records: 4-byte entries instead of 8 for new tables (181 -> 162 MB), kept per
  table so that 2.0's files open as they are, and `VACUUM`, which moves a table to them and
  gives the file's free end back (a million 2.0 customers: 200 -> 162 MB in 4.6 s).
  Left: Go, Rust and JavaScript batches; a batch message in the protocol.
- A6: a bigger default cache. **Done** (64 MiB, and `?cache_pages=` in the URI).
- B5: group commit in the server. Not done: the server still answers one request at a time.
- The wide-table suite (`mapsql_bench --suite wide`) for the layout map's case. **Done**; its
  first run found that rows of many short values took an overflow page per value (fixed).
- Done when: the benchmarks and example apps are measured again and published, with the
  decisions reviewed.

### Part 13: Packages and platforms (`v2/part_13`)
The last part, asked for on 2026-12-27 with Part 12's leftovers. The user chose a release
workflow that builds everything on a tag, PyPI through trusted publishing, and the first npm and
crates.io uploads by hand from their accounts; and the npm name `mapsql`, which npm refused as too
close to `mssql` and `mysql`, so the package is `@once-1296/mapsql`.
- Every package compiles MapSQL from the amalgamation: `pip install mapsql` (wheels for CPython
  3.11–3.14), `npm install @once-1296/mapsql` (addons prebuilt for five platforms, inside the package),
  `cargo add mapsql` (`bundled`), `go get .../bindings/go/v2`. **Done.**
- The JavaScript, Go and Rust bindings on Windows: CI's packages job builds and tests every
  package on Linux, macOS and Windows. **Done.**
- Release bundles for Linux x86-64 and ARM64 (manylinux_2_28), macOS ARM64 and x86-64, Windows
  x64 (`tools/release/make_bundle.py`, `.github/workflows/release.yml`). **Done.**
- Batches in Go (`mapsql.Batch`), Rust (`add_batch`/`run_batch`) and JavaScript (`runBatch`),
  and a Batch message in the protocol. **Done**: loading through a server in batches, 233 k rows
  a second against 53.5 k with 2.1's statement per row (4.3×).
- Group commit in the server: one sync for each round's commits, answers after it. **Done**:
  16 clients' synced commits, 4.8 k a second against 1.1 k (4.4×; SQLite with 16 threads: 600).
- The site: charts made from the benchmark data, a new home page and theme. **Done.**
- Done when: every package builds and passes its binding's tests on every platform, the
  release workflow makes every download, and the uploads are done (by the user).

## v3: speed and footprint

Asked for on 2026-12-27, after 2.2.0: optimise hard; cut the gap to SQLite to under 2× on the
major workloads and widen it where MapSQL leads; a smaller footprint; DuckDB and PostgreSQL as
rivals; a real company's schema; and the same security, quality and binding APIs. The plan came
from profiling 2.2 ([Profiling](docs/internals/profiling.md)): where MapSQL is slower it executes
4–18× more instructions per operation, at the same or better instructions per cycle, so v3 cuts
work per statement. Branches `v3/part_1` … `v3/part_10`; pushed for CI after parts 3, 6, 9 and 10,
each only once the benchmarks show the gain.

| v3 decision (accepted 2026-12-28) | Alternatives | Why |
|---|---|---|
| Keep libc for syscalls; replace only its allocator, with MapSQL's own arenas and slabs | Raw syscalls | The wrappers are under 2% of samples, malloc 10–30%; raw syscalls would end the macOS and Windows packages |
| A short list of `MAPSQL_OMIT_*` build options, each built and tested in CI; speed from templates and `if constexpr` kernels | Free `#ifdef`s for speed | LTO with native code changed scan speed by −40%; untested preprocessor branches would weaken the safety nets |
| Page checksums stay on every read, made faster | Verifying once, or not at all | Integrity is a v2 guarantee; the cost was the serial loop |
| An UPDATE that changes no indexed column writes in place | Append and re-index (2.x) | 40% of an update was index churn for keys that didn't change |
| Instructions per operation under Cachegrind are CI's regression check; timings are for releases | Timings in CI | Counts repeat exactly; timings on shared runners don't |
| The SQLite comparison keeps 2.x's schema and adds SQLite's best (`INTEGER PRIMARY KEY`) beside it | Switching | Continuity with the 2.x numbers without hiding SQLite's faster case |
| DuckDB from the system's package; PostgreSQL through libpq, in a throwaway cluster the benchmark starts (Unix socket, stopped at the end); both at one core and at all cores | A fetched DuckDB build; pgbench beside the benchmark; defaults only | The user's choices: no downloads in the build, one harness for every engine, like-for-like and parallel numbers side by side |
| Parallel scans across row groups are required in Part 6, tested under TSan | Optional | So the all-core columns are a real contest |
| The C API and file format stay compatible: 3.0 opens 2.x files, and bindings only gain | A clean break | Packages on four registries depend on them |
| The real-world schema is a Stack Exchange data dump, beside TPC-H | A private company's schema; TPC-H alone | A real company's production schema, public and licensed for reuse; TPC-H for comparison with published numbers |

1. **Profiling harness** (`v3/part_1`): `mapsql_profile`, `tools/perf/`, Cachegrind counts in CI,
   DuckDB and PostgreSQL in `mapsql_bench` (`MAPSQL_BENCH_RIVALS`, the `bench` preset).
2. **Quick wins** (`v3/part_2`): the hash-map clear after big transactions; interleaved CRC32C;
   an open-addressing page table; integer key comparison; restartable aggregate, sort and
   index-scan operators.
3. **Write path** (`v3/part_3`): in-place updates; inserts without intermediate rows; fewer WAL
   frames per commit.
4. **Read path and core types** (`v3/part_4`): table cursors; a one-pointer `Status`; values with
   inline text; per-statement arenas; a scan-resistant cache.
5. **Front end** (`v3/part_5`): a lean prepare path; the full syntax tree only for tools and
   diagnostics.
6. **Analytics** (`v3/part_6`): dictionary codes in filters and GROUP BY; selection vectors;
   typed kernels and zone maps; parallel scans.
7. **Footprint** (`v3/part_7`): varints, prefix-compressed B+tree leaves, default dictionaries;
   `MAPSQL_OMIT_*` options; a smaller library.
8. **Platform layer** (`v3/part_8`): MapSQL's own allocator; a measured Linux I/O backend.
9. **Rivals and a real schema** (`v3/part_9`): DuckDB and PostgreSQL in every suite, a Stack
   Exchange dump and TPC-H, every binding against its language's usual choice.
9.5. **The planner** (`v3/part_9_5`; added by the user on 2026-12-29 after Part 9's TPC-H run):
   correlated subqueries as semi and anti joins, join ordering, 128-bit DECIMAL aggregates,
   parallel hash joins.
9.6. **Social workloads** (`v3/part_9_6`; added by the user on 2026-12-29): a social-media
   suite (feeds over a follow graph, threads, likes, trending, notifications, many writers) and
   what MapSQL needs to beat every rival on it: top-N, index-order scans, index nested-loop
   joins with LIMIT, the commit path (Linux-specific where it pays).
10. **Hardening** (`v3/part_10`): the long differential, crash and fuzzing campaigns; security
    review; compatibility tests; a statement timeout and interrupt; and (the user, 2026-12-30)
    **a larger social dataset**: the social suite at ten times Super User's size (about 15M
    users, 100M follows, 30M likes, generated like `social.py`'s), with more detailed queries
    (feeds of users who follow thousands, threads of thousands of comments, trending by hour,
    unread counts) and many writers through the server, against every rival.

### The rest of v3, in sessions (re-planned by the user's request, 2026-12-30)

What is left is more than one session's work, so it is split into five. Each session ends by
committing, updating `HANDOFF.md` and its prompt, and recording its fixes and major changes in
the dashboard's change log (see the last session), so the next starts from the files alone.

| Session | Work | Ends with |
|---|---|---|
| A (2026-12-30) | Part 9.5 (done: decorrelation, join ordering, the new hash join, parallel joins, key filters, wide DECIMALs, top-N); its gate on TPC-H scale 10 and Super User; Part 9.6 begun: the social suite (`social.py`, `run.py social`), index joins | 9.5 committed and gated; 9.6's first commit; handoff |
| B (2026-12-30, part one, stopped at a checkpoint) | Done: TPC-H Q19 and the column layout's Q9/Q19 at scale 10 (pages read outside the pool's and page store's locks, filters in place; Q19 now level with PostgreSQL at 1 and 16 cores), CI's GCC 14 counts within 3% but `column/group` (+4.0%), `verify.sh` passing | two commits on `v3/part_9_6`; handoff (v3.8f) |
| B, continued (2026-12-31) | Done so far: CI's GCC 14 counts all within 3% (`column/group` -12.2%); the social reads (index order under a top-N, capped index joins, cheaper lookups, correlated subqueries through indexes: ahead of SQLite on the feed and timeline, behind on six smaller reads); many writers (other connections' commits refresh tables instead of reloading the catalog: `mapsqld` 16 clients 4.4k -> 6.3k commits/s, PostgreSQL 13.2k). Then the full runs: on the full social set (1.57M users, every engine) MapSQL is fastest on the feed (10x SQLite, 6x PostgreSQL), timeline, notifications, who to follow, trending and most writes, behind on six small reads, most followed and many writers; Super User much faster than Part 9; TPC-H answers all right (the 16-core column Q9/Q19 slowdown is the machine's cache, v3.8g); a tag's latest posts fixed after (6.8x behind -> ahead). Then the quiet-machine gate (4 rounds: 12 workloads faster, index lookups fixed back after it found them 7% slower), CI's counts within 3%, verify.sh. Pushed 2026-12-31; the dashboard moves to session D | `v3/part_9_5` and `v3/part_9_6` pushed; handoff (v3.8g) |
| B (as planned) | Part 9.6 finished: scans in index order that stop at a LIMIT (timelines, followers, a tag's posts), the commit path (MapSQL commits at 3.5 ms against PostgreSQL's 1.5 ms: count its syscalls first; Linux paths if they pay), many writers through the server, bulk loads; the social suite at Super User's size against every rival; the synthetic gate and GCC 14 instruction counts; push 9.5 and 9.6 for CI (ask first) | 9.6 committed, gated, pushed |
| C (2026-12-31) | Done: 9.6's leftovers (the server's sync thread: 16 clients 6.0k -> 8.8k commits/s; changed pages by binary search: 3x through `mapsqld` with free syncs; a batch's NULLs share a plan and indexes build in key order: the social load 124 -> 74 s; a parallel top-N: most followed 37 -> 14 ms at 16 threads); Part 10: a statement time limit and `mapsql_interrupt` (`MAPSQL_INTERRUPTED`, `mapsqld --statement-timeout`, 60 s by default), the campaigns (fuzzers clean; the differential found an evaluator bug from 2.x, fixed), the security review (Windows' `SO_EXCLUSIVEADDRUSE` fixed; an unseeded hash open), 2.2.0's fixture, `social3` (3x, the user's choice over 10x for the disk), the gate (median 1.002; social fastest on 21 of 36, social3 on 16 of 36) | `v3/part_10` pushed; handoff (v3.8h) |
| D + E (2026-12-31 to 2027-01-01, merged by the user) | Done: heavy changes left for v4.0 (`plans/v4.0.md`, which also takes v3.1's AI-era data); the hash seed (security 15); the final run on an idle machine (against 2.2: 73 of 74 faster, median 1.70x; social3 fastest on 16 of 36; TPC-H scale 1 all within 2x of SQLite and PostgreSQL; 6M differential queries clean); the docs (3.0.0 results, the planner, release notes); a contribution pipeline (CONTRIBUTING.md, SECURITY.md, issue forms, labels); version 3.0.0 with the Go module at `/v3`; the release with automatic publishing; `bsql-archive` (v1) and a cleaned `main` (3.0.0) | `releases/v_3_0_0`, tags `v3.0.0` and `bindings/go/v3.0.0`; site 3.0 = latest; handoff (v3.8i) |

The runs that take longest, and where they fall (times on this machine):

| Run | Time | Session |
|---|---|---|
| TPC-H scale 10: generate (20 s) and load DuckDB and both MapSQL layouts | ~35 min (the column layout's 20 of them) | A, D |
| TPC-H scale 10 queries, MapSQL alone, 1 and 16 cores, two passes | ~15 min | A |
| TPC-H scale 10 with every engine (SQLite and PostgreSQL loads add ~10 min; SQLite's queries alone run ~1 h, five of them to the 5-minute timeout) | ~2–2.5 h | D |
| Super User: queries of every engine (databases already loaded) | ~30 min | A, B, D |
| Social at Super User's size: load every engine, then the reads and writes (2,000 commits per write, per engine) | ~1 h | B, D |
| Social at ten times that (Part 10): generate, load every engine, run | ~3–4 h | C, D |
| Synthetic suites (`bench_stages.sh`, two interleaved rounds, 1M rows) | ~45 min | B, C, D |
| GCC 14 instruction counts in Docker (`tools/perf/ci14/run.sh check`) | ~25 min | B, C |
| Part 10's campaigns: differential and crash at `MAPSQL_TEST_SCALE`, fuzzers | 2–4 h, in the background | C |
| `tools/verify.sh` before each push | ~15 min | B, C, D |

The test bench (`/mnt/test_bench/mapsql-v3/`) holds ~100 GB of its 124: TPC-H scale 10's text
files go once loaded, and the larger social dataset needs scale 10's databases gone first (they
can be loaded again in session D).

The goals these serve (the user, 2026-12-29): faster than every rival on social-media workloads
(v3.0) and AI-era data (v3.1: vectors, similarity and hybrid search, agent memory); within 2×
of the best of SQLite and PostgreSQL at the same core count elsewhere, every query finishing;
DuckDB-style warehouse analytics may be conceded; security and ease of use tracked in every
part; Linux-specific paths where they pay, Windows and macOS kept working.

## Testing

- **Unit tests:** GoogleTest, run through CTest.
- **SQL behavior:** sqllogictest `.test` files, the format used by SQLite, DuckDB and CockroachDB.
- **Golden tests:** parse trees, diagnostics and `EXPLAIN` output compared with checked-in expected files.
- **Negative tests:** one for every error code and diagnostic.
- **Differential tests** against SQLite (STRICT tables), on the subset of SQL where the semantics match.
- **Metamorphic tests**, which need no reference database:
  - TLP (ternary logic partitioning): a query must return the same rows as the union of the same query filtered by `p`, by `NOT p` and by `p IS NULL`.
  - Layout equivalence: every layout returns the same results.
  - Index equivalence: results are the same with and without indexes.
- **Model-based random tests** for storage structures, checked against simple reference implementations.
- **Crash safety:** fault injection in the file layer.
- **Fuzzing:** libFuzzer on the lexer, parser and JSON parser.
- **CI:** ASan and UBSan builds. Every randomized test prints its seed so a failure can be replayed.

## Documentation

- `docs/` will be rebuilt with MkDocs Material and versioned with `mike`, so the v1 site stays online.
- Planned sections: getting started, language reference, layout guide, transactions, security, C API, a guide per binding, and internals.
- `documentation/` is the project book; Awwab writes its chapters.

## Status

- **Part 1: done** (branch `v2/part_1`).
  - Repository skeleton: CMake presets, CI, conventions.
  - Core utilities: `Status`/`Result<T>`, `StrongId`, `isa`/`cast`/`dyn_cast`, `Arena`, `Interner`.
  - Language spec v0: [lexical structure](docs/reference/lexical-structure.md) (accepted), plus
    [expressions](docs/reference/expressions.md), [types and values](docs/reference/types.md) and
    [statements](docs/reference/statements.md), accepted at the Part 4 check-in.
  - The lexer, the red-green syntax tree, the parser (recursive descent with Pratt expressions)
    with typed AST views, Rust-style diagnostics, the delimiter-based shell, and a parser fuzzer.
  - Done-when criteria met: the whole grammar parses (100 readable parser cases), golden and
    negative tests pass (340 tests in all), and the fuzzer ran 417,000 inputs clean under ASan.
- **Part 2: done** (branch `v2/part_2`).
  - File layer (POSIX, Windows, in-memory) and a fault-injecting file for tests, with a sector-level
    crash model ready for Part 9.
  - Pager: file header, CRC-32C page checksums, free list, 16 root slots; buffer pool with CLOCK
    eviction, pin counts and read/write guards.
  - Slotted pages, overflow chains, `LogicalType`/`Value`, and the record format, all described in
    [the storage format chapter](docs/internals/storage.md).
  - Done-when criteria met: buffer-pool tests pass, and the model-based random tests ran about
    6.4 million operations clean (`MAPSQL_TEST_SCALE=40`), including random I/O faults.
- **Part 3: done** (branch `v2/part_3`).
  - A strict JSON parser and writer; layout maps (`row`, `column`, `pax`, `hybrid`, with `plain`
    and `dict` encodings) with path-precise errors, normalized JSON and a JSON Schema.
  - Table storage: row groups with delete bitmaps, row-format blocks (records in slotted pages)
    and column-format blocks (PAX pages of mini-pages), overflow for big values.
  - The catalog as system tables; `Database` (create, open, tables, `ChangeLayout`); a `Session`
    that runs `CREATE TABLE … WITH LAYOUT | USING`, `DROP TABLE`, `ALTER TABLE … SET LAYOUT` and
    `SHOW TABLES | COLUMNS | LAYOUT`; the shell opens database files.
  - Done-when criteria met: the layout-equivalence test stores random tables in all four layouts
    and reads back identical rows (and frees every page on drop), and `SHOW LAYOUT` output fed to
    `SET LAYOUT` gives the same layout. The JSON fuzzer ran 17.8 million inputs clean after fixing
    the one bug it found.
- **Part 4: in review** (branch `v2/part_4`, not pushed yet).
  - The expression evaluator (vectorized, with exact DECIMAL arithmetic) and binder; the query
    binder (joins, subqueries with correlation, GROUP BY/HAVING, set operations, CTEs, views,
    DML with RETURNING); a rule-based optimizer (constant folding, predicate and projection
    pushdown); a vectorized executor with a hash join.
  - Constraints (PRIMARY KEY, UNIQUE, CHECK, FOREIGN KEY with CASCADE, SET NULL and SET DEFAULT),
    checked on the state each statement leaves; ALTER TABLE's column and constraint actions;
    views; EXPLAIN; the full shell (`.mode`, `.nullvalue`, `.read`, `.tables`, `.schema`).
  - The spec for review: `tests/expressions/` (13 files), `tests/sql/` (12 sqllogictest files,
    each run under every layout), and the pending-review tables of the types, statements and
    functions chapters.
  - Done-when criterion met: 1,000,000 random queries compared with SQLite 3.55.0 (built for the
    tests only) show no differences, and every one also passes a TLP check.
- **Part 5: in review** (branch `v2/part_5`, from `v2/part_4`).
  - The interpreter: LET/SET with typed, block-scoped variables (top-level ones last for the
    session), IF/ELSEIF/ELSE, WHILE, FOR over ranges and query rows, BREAK, CONTINUE, RETURN,
    RAISE, TRY ... CATCH with `error_code()`/`error_message()`.
  - Functions (callable in any expression, per row; read-only) and procedures (CALL; may change
    data), stored in the catalog, recursive up to 64 calls deep.
  - Done-when criterion met: `tests/sql/scripting.test`, `routines.test` and
    `script_errors.test` pass, error cases included; scripts run from the shell (`.read`, a pipe,
    `-c`).
- **Part 6: in review** (branch `v2/part_6`, from `v2/part_5`).
  - Prepared statements with `?`, `?N` and `:name` parameters; users with SCRAM-SHA-256
    credentials (`CREATE USER ... WITH PASSWORD`), SHA-256, HMAC and PBKDF2 written in-house.
  - The C API (`include/mapsql.h`, [reference](docs/reference/c-api.md)), the wire protocol, the
    `mapsqld` [server](docs/reference/server.md) and `mapsql://` connections; the amalgamation
    (`tools/amalgamate`).
  - Done-when criterion met: `tests/capi/capi_test.c` passes in embedded and server mode, built
    from the library and from the amalgamation.
- **Part 7: in review** (branch `v2/part_7`, from `v2/part_6`).
  - Bindings for C (header and shared library), C++ (RAII), Python (DB-API 2.0, a C extension),
    JavaScript (Node-API, for Node, Bun and Deno), Go (`database/sql`) and Rust (`mapsql-sys`
    and `mapsql`); see [the bindings reference](docs/reference/bindings.md).
  - Done-when criterion met on Linux and macOS: the shop example (`examples/`) prints the same
    output in all six languages, embedded and against a server. On Windows, C, C++ and Python
    so far.
- **Security fixes** (on `v2/part_7`, 2026-12-25): the review's twelve issues, eleven fixed and
  one by design; the wire protocol is now encrypted (Noise NX with X25519 and ChaCha20-Poly1305,
  written in MapSQL), connections never block the server, logins are limited and slowed per
  address, only superusers manage users, and database files are private. See
  [HANDOFF.md](HANDOFF.md) section 11.
- **Part 8: in review** (branch `v2/part_8`, local).
  - B+tree, hash (linear hashing) and zone-map indexes in the pager's pages; order-preserving
    key encoding; `CREATE [UNIQUE] INDEX … USING btree | hash | zonemap`, `DROP INDEX`,
    `SHOW INDEXES`, and indexes in layout maps (`SHOW LAYOUT` round-trips them).
  - `PRIMARY KEY` and `UNIQUE` have their own indexes, and constraints are checked through
    indexes instead of reading whole tables. The optimizer picks an index for equalities, ranges
    and `IN` on its leading columns; zone maps let scans skip row groups.
  - Done-when criterion met: results match with and without indexes (80,000 differential
    queries compared with SQLite both ways, and 60,000 targeted queries), and the B+tree and
    hash index model tests pass (B+tree: eight seeds of about 500,000 operations per page size).
- **Part 9: in review** (branch `v2/part_9`).
  - `BEGIN`, `COMMIT`, `ROLLBACK`, `SAVEPOINT`, `ROLLBACK TO` and `RELEASE`; autocommit for
    each top-level statement; a failed statement inside a transaction changes nothing; `TRY`
    undoes its block before `CATCH`.
  - A page-level write-ahead log with commit frames, checkpoints and crash recovery
    ([the storage chapter](docs/internals/storage.md)); one writer with snapshot readers, many
    connections per process (the server gives each client one), and a file lock against other
    processes.
  - Done-when criterion met: a crash injected at every one of a workload's 26,456 I/O points
    (with random survival of unsynced sectors, and crashes during recovery too) recovers to
    exactly the committed transactions; the pager's model test does the same with random
    faults and savepoints.
- **Part 10: in review** (branch `v2/part_10`).
  - Roles (`CREATE ROLE`, `GRANT role TO user`, nested), `GRANT` and `REVOKE` of `SELECT`,
    `INSERT`, `UPDATE`, `DELETE`, `TRUNCATE`, `REFERENCES`, `ALTER` and `DROP` on tables and views
    (`SELECT`, `INSERT`, `UPDATE` and `REFERENCES` also per column), `CREATE ON DATABASE`, and
    `WITH GRANT OPTION`; owners for what users create; views read with their owner's privileges.
  - Checks on every statement: queries and changes from their bound plans (each column read, each
    table scanned), definitions by kind; superusers and sessions without a user skip them.
  - Done-when criterion met: the privilege matrix (`tests/unit/engine/privilege_matrix_test.cpp`,
    six users by seventeen statements) passes in this process and through a server.
- **Review of Parts 4 to 10: done** (2026-12-26): every decision pending review was accepted.
- **Part 11: done, released as v2.0.0** (branch `v2/part_11`, tag `v2.0.0`).
  - The bindings' transaction helpers (Python's PEP 249 transactions, Go's `BeginTx`, Rust's and
    C++'s guards, JavaScript's `db.transaction`), on a new `mapsql_in_transaction`.
  - Long campaigns: 18,000,000 queries compared with SQLite, 52,912 more crash points, model tests
    at 100× scale, and four fuzzers under ASan and UBSan, one of them new (whole statements).
  - The master benchmark against SQLite (`tests/bench/`), and the performance fixes it led to;
    five example apps in five languages that measure what each feature buys.
  - The documentation site, built with MkDocs Material and versioned with `mike` beside v1's.
  - [Results](docs/results/index.md) has every number.

- **Part 12: done, released as v2.1.0** (branch `v2/part_12`, tag `v2.1.0`, 2026-12-27). A1, A2, A4, A5, A6,
  B1, B2, B3, compact records with `VACUUM`, and the wide and timeseries suites; B5 is left. The
  benchmarks and example apps were measured again, and [Case studies](docs/results/case-studies.md)
  says where MapSQL fits. The decisions below await review.

| Part 12 decision | Alternatives | Why |
|---|---|---|
| Plans are kept per connection, per statement text, in the parse cache (64 texts) | One cache for the database | Plans point into a connection's own catalog objects; no locking |
| A kept plan is dropped when the schema version changes: any DDL, owner change, or catalog reload (another connection's commit, a rollback) | Tracking which tables each plan uses | Simple and safe; the reload already happens. Coarse: another connection's commit of any kind drops every plan |
| Parameters bind as typed slots; a plan is kept for one set of parameter types. A NULL, or a value a function looks at while binding, isn't kept | Re-planning per value | The common case (same types every run) gets the speed; the rest stays exactly as before |
| Privileges are checked on every run, on the plan as bound | Checking once | GRANT, REVOKE and SetUser take effect at once |
| No plan is kept while the session has script variables | Tracking which names a plan used | A variable that later shares a column's name must still be an error |
| A row-format record may fill a page; only values over a quarter page move to overflow chains | A quarter-page record limit (2.0) | A row of many short values took an overflow page per value |
| An index applies the equality it finds exactly; the scan doesn't check it again (not for REAL or DOUBLE columns) | Always re-checking | Lets counts and lookups skip reading rows; REAL and DOUBLE keys don't match SQL equality for NaN and -0 |
| Row-group totals are kept in memory per table store, made on first use and dropped when the group gains or loses a row | Stored in the file with the zone map | No format change, and always exact; the first query over a group reads it once |
| Totals answer count, min, max, and sums and averages of integers and DECIMALs only; REAL and DOUBLE sums, and integer averages, read the rows | Summing floats per group too | A float sum depends on the order of additions; answers must not depend on how a table is stored |
| A batched DELETE that meets a row that isn't live keeps the rows before it deleted and fails, as row by row | All or nothing within the batch | The statement's savepoint undoes it either way; the same result as before |
| A kept plan keeps its built operators only when every one can start over; the others are built per run | Making every operator restartable now | The one-row statements that gain most use only those; sorts, joins and aggregates can follow |
| A batch runs as one statement: every row or none; through a server, one statement per row inside a savepoint until the protocol has a batch message | A statement per row with no atomicity (JDBC) | One statement's guarantees are what callers expect of one call; the protocol change can come with Part 13 |
| Python's `executemany` runs batches of a thousand rows; a failed batch changes nothing, earlier ones stay in the transaction, and `changes` is then the last batch's | One batch for everything; per-row statements as before | Memory stays bounded, and it behaves as sqlite3's does on errors |
| A node split by a key past its end keeps three quarters of its bytes (two thirds of an internal node) | SQLite's one-key new node; always halving | Keeps every node at least a quarter full, which erases and `Check` rely on, while in-order loads fill nodes three quarters |
| The B+tree remembers its last leaf to append keys in order, checking the page's entry count each time and forgetting it on any other change | A descent per insert | Most bulk loads and logs bring keys in order; the check means a stale memory is never used |
| Records get a version: compact (4-byte entries, a u16 offset and length) for new tables in pages up to 32 KiB; wide (2.0's 8-byte entries) for 2.0's tables and 64 KiB pages | Changing every file at once; one width for all page sizes | Rows of short text are a tenth smaller (a million customers: 181 -> 162 MB) and 2.0's files open as they are; a u16 can't reach past 32 KiB |
| Each table keeps its record version in its root page's header (the first reserved byte, 0 in 2.0's files) | A file-wide flag; a catalog column | 2.0 wrote 0 there, so old tables read as wide with no migration step, and a file can hold both while it is moved over |
| Opening a 2.0 file marks its catalog as version 3, and the catalog's own tables keep wide records | Bumping the catalog version only when the first compact table appears | 2.0 then reads the catalog and refuses the file as "from a newer MapSQL" instead of misreading a compact record; the upgrade on open is how 1 -> 2 worked |
| `VACUUM [table]` moves tables to compact records, superusers only, and gives back the space it frees | Converting on open; a separate migration tool | Converting is a full rewrite, so it runs when asked; the same statement reclaims deleted rows' space, which nothing did before |
| VACUUM compacts in place: the pager hands out the lowest free page, a table whose copy grew the file is written once more, then the catalog, and the free end of the file is cut off at the next checkpoint | Copying the database into a new file (SQLite's VACUUM); moving pages with pointer maps | Needs no second file and no page-level pointer tracking; a million 2.0 customers: 200 MB -> 162 MB in 4.6 s |

- **Part 13: done, released as v2.2.0** (branch `v2/part_13`; tags `v2.2.0` and
  `bindings/go/v2.2.0` on `releases/v_2_2_0`, 2026-12-27). Packages, Windows bindings, bundles
  for five platforms, batches everywhere and group commit. Published: `mapsql` on PyPI,
  `@once-1296/mapsql` on npm, `mapsql` and `mapsql-sys` on crates.io, the Go module through
  proxy.golang.org, the GitHub release (32 files), and the site at /2.2/ and /latest/; each
  checked by installing it into an empty folder and running it. Decisions pending review in the bindings and server chapters
  (`docs/decisions.md`, "Made in Part 13").

- **v3 Part 1: done** (branch `v3/part_1`). `mapsql_profile` and `tools/perf/` (perf record and
  stat on the measured loop, stack folding by subsystem, a syscall counter, Cachegrind instruction
  counts, run comparisons); CI's instruction-count job; DuckDB and PostgreSQL (one core and all
  cores) and SQLite with an INTEGER key in `mapsql_bench` (`bench` preset); the 2.2 baseline
  measured in every suite. [Profiling](docs/internals/profiling.md) explains the numbers.
- **v3 Part 2: done** (branch `v3/part_2`). Maps of pages replaced instead of cleared after big
  transactions (lookups after a load: 5× faster); CRC32C in three interleaved lanes; an
  open-addressing page table; B+tree nodes with a key-length hint, binary-searched, and keys
  compared a word at a time (catalog version 4); aggregates and sorts reused by kept plans, with
  aggregates added a batch at a time. At a million rows on one core: key lookups +28% (row) and
  +43% (column, now ahead of SQLite), counts through an index +78%, updates +29%, scans +23%;
  instructions per lookup −31%.
- **v3 Part 3: done** (branch `v3/part_3`). In-place updates: a row keeps its ID and its index
  entries when no indexed column changes and its new values fit, decided before anything is
  written; the UPDATE's assigned columns travel with its plan, so unchanged keys skip their
  uniqueness lookups and the old row isn't read twice. Records encode into a kept buffer. At a
  million rows on one core: updates 2.3× 2.2's rate (row layout, 103k/s) and 2.3× (column),
  instructions per update −55% and −62%; batched loads −8% instructions.
- **v3 Part 4: done** (branch `v3/part_4`). Index scans read rows a batch at a time straight
  into vectors; `Status` is one pointer; column values read straight into vectors on lookups;
  `common/hot.h`'s annotations where a measurement asked for them. At a million rows on one core:
  ranges of 100 keys 3.1× 2.2's rate (row, 79k/s; 0.72× SQLite) and 4.6× (column); instructions
  per range −78%, per lookup −37% to −40%. A scan-resistant cache and inline value bytes were
  measured and left out (decisions).
- **v3 Part 5: done** (branch `v3/part_5`). A prepared statement is parsed once, into the
  connection's cache (embedded and in the server); the green tree no longer hash-conses tokens.
  Preparing and running a new statement: 123k/s -> 182k/s (+48%, 0.43× SQLite), instructions
  −34% against 2.2. The full syntax tree stays (decisions).
- **v3 Part 6: done** (branch `v3/part_6`). Parallel scans for aggregates (`threads`, one per
  core by default): chunks of 8 row groups aggregated apart and merged in order, exact for
  counts, integer and DECIMAL sums, min and max; tested under ThreadSanitizer, now a CI job. A
  GROUP BY of one column has a table of its own; strings compare once; zone-map bounds encode
  once per scan. At a million rows: GROUP BY on the column layout 21/s -> 41/s on one thread and
  123/s on 16 (5.8×), a filtered aggregate 30/s -> 165/s. Row-format and PAX scans stay on one
  thread (measured: wide rows lost on several). Dictionary codes wait for Part 7's defaults.
- **v3 Part 7: done** (branch `v3/part_7`). An index entry keeps its row ID once: a B+tree whose
  keys end with their values stores no second copy (a flag in each node; 2.x trees open as
  before), so a BIGINT index's entries take 19 bytes, not 27, and a million-row table with three
  indexes 183 MB, not 204 MB. The shared library drops the sections nothing calls (3.04 → 2.88 MB
  of code and data), and `MAPSQL_OMIT_NETWORK` builds it without the server, `mapsql://` and their
  cryptography (2.67 MB), as a CI job. Against Part 6: a median of 1.00 over 74 timed workloads,
  lookups by key +5–10%, instructions per index lookup −3%. Default dictionaries, varints and
  prefix-compressed leaves were left out (decisions).
- **v3 Part 8: done** (branch `v3/part_8`). Allocations out of the hot paths: what a
  statement's run needs (its batches, key values and row IDs, an UPDATE's rows, a table's fetch
  plan, row-group headers and record buffers) is kept by whatever uses it and filled again on
  the next run, and an INSERT, UPDATE or DELETE without RETURNING hands on only its count. A key
  lookup allocates 5 times instead of 23, an update 15 instead of 128, a column-layout insert 20
  times a row instead of 88. Instructions per operation with GCC 14: lookups −24% to −36%,
  updates −41% to −51%, loads −14% to −43%. Against Part 7 at a million rows: a median of 1.05
  over 74 timed workloads; one-transaction loads +48% to +64% (the hybrid layout's too, which Part
  6 had slowed), lookups by key +8% to +20% and through an index +3% to +41%, updates by key
  +19% to +41% (timed apart: the suite's update rounds are noise). A Linux-specific I/O path was measured and not
  built: a commit is already one `fdatasync` and three writes (decisions). A second round took the
  small wins: the log's frames go to the file together and a checkpoint's runs of pages in one
  write each (a bulk load's kernel time −35%), filters narrow a kept selection in place, an
  aggregate without GROUP BY no longer files its one group under an empty key, and an UPDATE
  that assigns no key column skips the full constraint check. Instructions with GCC 14 against
  the first round: updates −10% to −11%, index lookups −3%, ranges −2%, windows −1% to −2%.
- **v3 Part 9: done** (branch `v3/part_9`). Real data against every rival
  (`tools/perf/realdata/`): TPC-H at scale factor 10 and Super User's Stack Exchange dump in
  MapSQL, SQLite, DuckDB and PostgreSQL at 1 and 16 cores, every answer checked against SQLite's,
  and each binding against its language's usual SQLite library. What the data found and Part 9
  fixed: a DECIMAL bound as text now has one type per scale, so a batch of decimals runs on one
  plan (TPC-H's lineitem loads 2× faster); a condition every branch of an OR has becomes a
  condition of its own (Q19: 1,100× faster at scale 0.01); the Python and Node bindings' own
  costs (lookups 26% and 50% faster). MapSQL now beats each language's SQLite on lookups and
  aggregates in Python, Go, Rust and C++ (Node's lookups are 7% behind), matches SQLite on Super
  User's lookups and is 3–22× faster on its aggregates (column layout). TPC-H showed where the
  planner falls short: 11 of 22 queries don't finish (correlated subqueries, 6–8-table joins,
  18-digit DECIMAL sums), and those that do run 5–200× behind DuckDB: the work of Part 9.5.
  Against Part 6 (the last push): a median of 1.14 over 74 timed workloads; instructions level
  with Part 8.
- **v3 Part 9.5: done** (branch `v3/part_9_5`, 2026-12-30). The planner and
  joins TPC-H needed: correlated EXISTS, NOT EXISTS and scalar aggregates become semi, anti and
  left joins; joins are ordered from row counts and unique keys, the smaller side hashed; a new
  hash join (a chained table probed a batch at a time) that also runs in parallel under
  aggregates, build sides read in parallel; one-column joins hand their keys to the probe
  side's scan as a bit filter; ORDER BY ... LIMIT keeps only the rows it needs; sums of DECIMALs
  have 38 digits (128-bit, `common/int128.h`). At scale 1 every TPC-H query finishes, every
  answer matches SQLite's (DuckDB's where SQLite times out), and each is within 2× of the best of
  SQLite and PostgreSQL at the same core count, most of them ahead (Q9 3× faster than both at 1
  and 16 cores; Q2 the closest, 1.8× SQLite at one core). At scale 10 all 22 finish and match;
  21 are within 2× (most 2–15× ahead of PostgreSQL at 16 cores); Q19 was 2.9× and 12×, and
  the column layout's Q9 and Q19 scaled 100× from scale 1. **Fixed in session B** (`46282b3b`):
  pages are read outside the buffer pool's and page store's locks, so a parallel scan of a file
  bigger than the cache no longer queues on one disk read, and filters keep rows in place.
  Column Q19 4.80 s / 1.21 s (PostgreSQL 4.97 s / 1.19 s), column Q9 7.4 s / 1.79 s (was 55 s):
  all 22 now within 2× at scale 10.
- **v3 Part 10: done** (`v3/part_10`, session C, 2026-12-31; HANDOFF v3.8h): a statement time
  limit and `mapsql_interrupt`, the long campaigns (the SQLite differential's 12M queries found a
  wrong-answer bug in the evaluator from 2.x, fixed), the security review of v3 (findings 13-23),
  a 2.2.0 file read, changed and checked in 3.0, the social suite at 3x in every engine, and 9.6's
  leftovers (many writers, loads, most followed). Left for session D: a tag's latest posts at
  scale, the commit path, the small reads' per-query cost, most followed's late
  materialization.
- **v3 Part 9.6: done** (`v3/part_9_6`; session B's first part, 2026-12-30, also
  brought CI's GCC 14 instruction counts back within 3% except `column/group`, +4.0%). The social suite (`social.py`: Super User's
  users, posts and comments with a made-up follow graph, likes, tags and notifications; 18
  reads and writes in `run.py social`), and index joins: a join whose other side is small looks
  its keys up in an index instead of hashing the table (a post's thread 150× faster at the
  sample's size; home feeds and followers still 1.5× behind SQLite).

