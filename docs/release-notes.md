# Release notes

## 2.0.0 (2026-12-26)

The first release of MapSQL, version 2 of Custom SQL Journey: a database written from scratch,
in eleven parts.

**Storage and layouts.** Pages with CRC-32C checksums, a buffer pool with CLOCK eviction, slotted
pages and overflow chains; tables as column groups in `row`, `column`, `pax` or `hybrid` layouts
chosen by JSON layout maps, with `plain` and `dict` encodings; a self-describing catalog.

**SQL.** A lossless lexer, a recursive-descent and Pratt parser with error recovery and
rustc-style diagnostics; a binder, a rule-based optimizer (constant folding, predicate and
projection pushdown, index choice) and a vectorized executor: joins of every kind, subqueries,
aggregates, set operations, CTEs, views, constraints with cascades, `ALTER TABLE`, `EXPLAIN`.

**Scripting.** Variables, `IF`, `WHILE`, `FOR`, `TRY … CATCH`, stored functions and procedures.

**Indexes.** B+tree, hash (linear hashing) and zone maps; constraints checked through them.

**Transactions.** `BEGIN`, `COMMIT`, `ROLLBACK`, savepoints; one writer with snapshot readers;
a page-level write-ahead log with checkpoints and crash recovery; file locking.

**Access control.** Users with SCRAM-SHA-256, superusers, roles, `GRANT`/`REVOKE` on tables,
columns and the database, owners, view owner rights.

**Anywhere.** A C API for embedded and network use; `mapsqld` with an encrypted protocol (Noise
NX), login limits and non-blocking connections; bindings for C, C++, Python (DB-API), JavaScript
(Node-API), Go (`database/sql`) and Rust, each with transaction helpers; a one-file amalgamation.

**Measured.** Against SQLite 3.55.0 at a million rows: 2.5× faster at grouped aggregation and 2×
at synced commits; zone maps make time windows 141× faster than scans; SQLite stays faster at
single-row work. See [Benchmarks](results/benchmarks.md) and the [example apps](results/apps.md).

**Tested.** About 920 tests on Linux (GCC, Clang, both with ASan and UBSan), macOS and Windows;
18 million random queries compared with SQLite; a crash injected at every I/O point of a
workload; model tests of the pager, B+tree, hash index and table store; a privilege matrix in
both modes; fuzzers for the parser, JSON, the server's protocol and whole statements. See
[Testing campaigns](results/testing.md).

**Known limits.** One process at a time per database file; the server answers one request at a
time; no window functions, `WITH RECURSIVE` or updatable views yet; JavaScript, Go and Rust
bindings aren't built on Windows yet; no packages on PyPI, npm or crates.io yet (use the release
bundle).
