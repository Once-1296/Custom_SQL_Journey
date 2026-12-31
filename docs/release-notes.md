# Release notes

## 3.0.0 (2027-01-01)

v3: speed and footprint. Files, SQL and the protocol keep 2.2's design; nearly everything that
runs per row was profiled and made faster, and MapSQL now measures itself against DuckDB and
PostgreSQL as well as SQLite, on real data. [The 3.0.0 results](results/benchmark-3.0.0.md) have
every number.

**Faster than 2.2 everywhere.** Of the 74 synthetic workloads at a million rows, 73 are faster by
more than 5% and none is slower; the median is 1.70×. Lookups through an index 7.5–12.9×, column
aggregates 6.8–9.4×, updates by key 3.2–5.7×, ranges of keys 3.7–7.3×. MapSQL is now level with
SQLite on lookups at a million rows (916 k against 897 k a second through an index) and 46× ahead
on a column GROUP BY. In-place updates, batched index fetches, a one-pointer `Status`, kept
buffers instead of allocations, a faster CRC-32C and B+tree nodes searched by key length did most
of it.

**Parallel queries.** `?threads=N` (one per core by default) splits a scan of the column layout
under an aggregate, a GROUP BY or an `ORDER BY ... LIMIT` among threads, and since this release
the filters, functions and hash-join probes above the scan run on every thread too. Results are
exactly a one-thread run's (row order, counts, integer and DECIMAL sums).

**A planner for real queries.** Correlated `EXISTS`, `NOT EXISTS` and scalar aggregates become
joins; inner joins are ordered by table size and hash their smaller side; `(a AND b) OR (a AND
c)` is factored so join keys hash; a small join looks rows up through an index; and `ORDER BY
... LIMIT` reads in an index's order and stops early. All 22 TPC-H queries now finish (half
didn't in 2.2) and answer as SQLite does, within 2× of the best of SQLite and PostgreSQL at the
same core count at scale 1. See [Query planner](internals/planner.md).

**Social-network workloads.** On a social network of 4.7M users and 35M follows, MapSQL is the
fastest of five engines on the home feed (7× PostgreSQL, 10× SQLite), timelines, who to follow,
trending tags and most reads at 16 cores. It is still behind on the smallest single-row reads at
one core (by 10–30%) and on writes against PostgreSQL.

**Wide DECIMAL sums.** `sum` of a `DECIMAL(p, s)` is `DECIMAL(38, s)`, added in 128 bits, and
arithmetic with such a value is wide too; columns still hold up to 18 digits
([Types](reference/types.md)).

**Statement time limits and interrupts.** `mapsql_statement_timeout(db, ms)` or
`?statement_timeout=MS` stops a statement that runs longer, and `mapsql_interrupt(db)` stops one
from another thread, both with the new code `MAPSQL_INTERRUPTED` (16; Python's
`OperationalError`). `mapsqld` limits each statement to 60 s by default
(`--statement-timeout MS`).

**A faster server.** `mapsqld` syncs the log on a thread of its own while it keeps answering,
each answer still waiting for the sync that covers what it saw: 16 clients 6.0 k → 8.8 k synced
commits a second. Each transaction now finds the pages other connections changed by binary
search instead of walking every remembered commit.

**Loads and indexes.** A batch whose rows hold NULLs shares one plan (it ran a statement per row);
`CREATE INDEX` reads only the key's columns and inserts its entries in key order. Loading the
social network: 124 → 74 s.

**Smaller.** Index entries keep their row ID once (27 → 19 bytes: a 1M-row table with three
indexes 204 → 183 MB); the shared library is linked with `--gc-sections` (−5%), and
`MAPSQL_OMIT_NETWORK` builds it without the server, the protocol and the crypto (−12%).

**Security.** A statement can no longer hold `mapsqld` forever (the time limit). On Windows the
server listens with `SO_EXCLUSIVEADDRUSE`, so no other program can bind its port and take its
connections. Hash joins and GROUP BY seed their key hashes per process, so keys can't be chosen to
make them quadratic. [The review of everything v3 changed](results/testing.md#security-review-30)
is with the testing campaigns; what is left open is in [`plans/v4.0.md`](https://github.com/Once-1296/Custom_SQL_Journey/blob/main/plans/v4.0.md).

**Fixed.** Inside an `AND` or `OR`, a constant could read NULL on a batch that followed a smaller
one which hadn't needed it: wrong answers on PAX tables with very small row groups, in 2.x too
(found by the differential test against SQLite, 12M queries since without a difference).

**Tested.** About 1,080 tests on every push, now with ThreadSanitizer and a Cachegrind job that
fails on 3% more instructions; before the release, 12M differential queries, the crash and model
campaigns at scale, four fuzzers for an hour each, and 2.2.0's own files opened, read, changed and
checked ([Testing campaigns](results/testing.md#the-30-campaign)).

**Upgrading from 2.2.** SQL, the C API and the protocol are unchanged; a 2.2 client talks to a
3.0 server and the other way round. **Files**: 3.0 opens 2.2's files and marks them as catalog
version 4 (B+tree key-length hints), after which 2.2 refuses them; keep a copy if you need to go
back. **Go**: the module path ends in `/v3` (`go get
github.com/Once-1296/Custom_SQL_Journey/bindings/go/v3`); change the import. The shared
library is `libmapsql.so.3` (`libmapsql.3.dylib` on macOS) as the major version changed; its C
API is 2.2's plus the new calls, so a program built against 2.2 builds against 3.0 unchanged. A
server's statements now stop after 60 s unless `--statement-timeout` says otherwise. `avg` of a `DECIMAL`
is still `DECIMAL(18, s)`-sized, so an average of 10¹² or more is out of range (planned for v4).

## 2.2.0 (2026-12-27)

Part 13, the roadmap's last: MapSQL in every language's package registry, on every platform,
and a server that shares its syncs.

**Packages.** `pip install mapsql`, `npm install @once-1296/mapsql`, `cargo add mapsql` and `go get
github.com/Once-1296/Custom_SQL_Journey/bindings/go/v2`. Each compiles MapSQL in from the
amalgamation, so nothing else needs installing: wheels for CPython 3.11 to 3.14 and npm addons
come prebuilt for Linux (x86-64, ARM64), macOS 14+ (Apple silicon, Intel) and Windows (x64);
the Rust crate and the Go module compile it with the machine's C++20 compiler. The JavaScript,
Go and Rust bindings now work on Windows too. Note the Go module's new path, ending in `/v2`,
and that it compiles MapSQL in by default (`-tags mapsql_shared` or `mapsql_static` link a
build, as 2.1 did).

**Bundles for five platforms.** The shell, the server, the C library and its headers for Linux
x86-64 and ARM64 (glibc 2.28 or later), macOS ARM64 and x86-64 (14 or later) and Windows x64,
built by `.github/workflows/release.yml` on the release tag, with the amalgamation and the
examples.

**Batches everywhere.** Go's `mapsql.Batch` as `Exec`'s argument, Rust's `add_batch` and
`run_batch`, JavaScript's `statement.runBatch(rows)`, beside Python's `executemany` and C++'s
`AddBatch`: one statement for many rows, every row or none. Through a server a batch now
crosses as one Batch message and runs as one statement there: 233 k rows a second in batches of
1,000, against 53.5 k with 2.1's statement per row (4.3×).

**Group commit.** The server handles the request waiting on each connection, syncs the log once
for all their commits, and only then answers: 4.8 k synced one-row commits a second from 16
clients, 4.4× as many as with a sync per commit and 8× SQLite's with 16 writer threads, and no
client ever sees a commit before it is on the disk.

**The site.** A new home page and theme, and charts made from the benchmark data (where each
engine is faster, every layout against SQLite, what each feature buys as the table grows, and
2.0 to 2.1), each with its numbers in a table beneath.

**Fixed.** `mapsql_reset` now drops a batch not yet run: a row that failed to bind left the rows
before it waiting, and the next batch on that statement inserted them too (Python's
`executemany` on a reused cursor). Docs: the timeseries summary is 53× SQLite's rate and the
wide report 10.6× (2.1's notes rounded them from rounded values to 54× and 10.5×).

The JavaScript package is **`@once-1296/mapsql`**: npm keeps unscoped names that look like other
packages' (`mapsql` is close to `mssql` and `mysql`) for those packages.

**Upgrading from 2.1.** Files, SQL and the C API are unchanged. Protocol 2 gains the Batch
message, announced by the server: a 2.2 client still talks to a 2.1 server, and a 2.1 client
to a 2.2 server. Go programs change their import path to `.../bindings/go/v2`.

## 2.1.0 (2026-12-27)

Part 12: closing the gap with SQLite where MapSQL trails, and widening it where MapSQL leads.
[Case studies](results/case-studies.md) says where that leaves each kind of application.

**Faster single-row work.** A prepared statement keeps its plan, and its operators where they can
start over, between runs (64 statements per connection; any schema change drops them); scans
decode straight into typed vectors; an index applies the equality it finds, so counts and lookups
read no more rows than they need. Key lookups at 10,000 rows: 182 k to 422 k a second (SQLite:
616 k); at a million, 44.5 k to 81.0 k (SQLite: 290 k).

**Batches.** `mapsql_add_batch` and `mapsql_run_batch` run a statement once for each row of
parameters, as one statement: every row or none. An `INSERT ... VALUES (?, ...)` takes the whole
batch in one run. Python's `executemany` and C++'s `AddBatch`/`RunBatch` use them. Loading a
million customers in one transaction: 18.8 s with 2.0.0, 2.6 s now (SQLite: 0.9 s); with a
commit every thousand rows, 3.3 s, as fast as SQLite.

**Totals per row group.** `count`, `min`, `max`, and sums of integers and DECIMALs come from
totals kept for each row group a query's filters pass whole: a quarter's count, peak and energy
over a million events 53× faster than SQLite. Deletes mark whole row groups at once: retention
deletes 3.5× SQLite's rate.

**Smaller files.** New tables use compact records (4-byte entries for variable-size values, 8
before): a million customers take 162 MB instead of 181 MB. **`VACUUM [table]`** writes tables
again in the current format and gives the file's free end back.

**Also.** A 64 MiB cache per connection by default, and `?cache_pages=` in the URI; B+trees append
keys that arrive in order to their last leaf and keep in-order splits three quarters full; the
benchmark has `--suite wide` (the layout map's case: a report over a 48-column table 10.6×
faster than SQLite) and `--suite timeseries`.

**Fixed.** A row of many short values took an overflow page for each value: records may now fill
a page, and only values over a quarter of a page move out.

**Upgrading from 2.0.** 2.1 opens 2.0's files as they are, and marks their catalog as version 3,
after which MapSQL 2.0 refuses them ("from a newer MapSQL"). Their tables keep 2.0's records, and
work as before, until `VACUUM` converts them: a million customers from 2.0 go from 200 MB to
162 MB in 4.6 s.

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
