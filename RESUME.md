# MapSQL on a résumé

Notes for presenting this project: a one-line entry, a short paragraph, bullet points to pick
from, and what to be ready to talk about. Every number here is measured and reproducible from
the repository (`docs/results/`).

## One line

**MapSQL**: a relational database engine in C++20, built from scratch with no dependencies: SQL, ACID
transactions, indexes, an encrypted client–server protocol, and bindings for six languages.
*(C++20, CMake, Python, JavaScript, Go, Rust)*

## A short paragraph

Designed and built MapSQL, a relational database written from scratch in about 46,000 lines of
C++20 with no dependencies, whose distinctive feature is per-table physical storage chosen by a
JSON layout map (row, column, PAX or hybrid) while queries stay plain SQL. It has a
recursive-descent and Pratt parser, a binder, a rule-based optimizer and a vectorized executor;
serializable transactions over a page-level write-ahead log with crash recovery; B+tree, hash and
zone-map indexes; a scripting language; users, roles and privileges; an encrypted protocol
implemented from the RFCs; and bindings for C, C++, Python, JavaScript, Go and Rust. Correctness
was checked by comparing 18 million random queries against SQLite, by injecting a crash at every
I/O point of a workload, and by fuzzing. A performance round against SQLite then made it faster
than SQLite where its design fits (time-series summaries 53×, analytics 4–10×) and documented,
case by case, where it doesn't.

## Bullet points (pick three to five)

- Built a relational database engine from scratch in **C++20 (~46,000 lines, no third-party
  dependencies)**: lexer, recursive-descent/Pratt parser with error recovery, binder, rule-based
  optimizer (predicate and projection pushdown, index selection), and a **vectorized executor**.
- Designed **configurable physical storage**: each table's layout (row, column, PAX, hybrid column
  groups, dictionary encoding) is chosen by a JSON layout map; the same SQL runs on all of them.
- Implemented **ACID transactions**: a page-level write-ahead log with checksummed frame chains,
  checkpoints and crash recovery; snapshot readers with one writer (**serializable**); savepoints
  via an in-memory undo log. Verified by **injecting a power loss at every one of 26,456 I/O
  points** of a workload (79,000 crash runs, and 30,160 more since) and recovering exactly the
  committed transactions.
- Verified query correctness with **differential testing against SQLite: 18 million random
  queries, zero differences**, plus metamorphic (TLP) checks and model-based tests of every
  storage structure.
- Wrote **B+tree, linear-hashing and zone-map indexes**, chosen by the optimizer and kept by every
  change; constraints (primary keys, unique, foreign keys with cascades, checks) enforced through
  them.
- Built a **client–server mode** with an encrypted protocol (**Noise NX: X25519,
  ChaCha20-Poly1305, SHA-256**, implemented from the RFCs and checked against their test vectors)
  and **SCRAM-SHA-256** logins; users, roles and `GRANT`/`REVOKE` down to columns.
- Shipped **bindings for six languages** from one C API (Python DB-API C extension, Node-API addon,
  Go `database/sql` driver, safe Rust crates, a C++ RAII wrapper), with one example program
  checked in all six, embedded and over the network, in CI on Linux, macOS and Windows.
- Wrote a benchmark harness against SQLite and profiled with callgrind: MapSQL is **2.5× faster
  than SQLite at grouped aggregation and 2× at synced commits** on a million rows; zone maps make
  time-window queries **141× faster** than scans. The profiling-driven fixes (in-place B+tree
  pages, a parse cache, direct column reads, hardware CRC-32C) made key lookups **up to 5×
  faster**. Reported SQLite's leads (single-row operations) just as plainly.
- Ran a **performance round aimed at SQLite's leads and MapSQL's strengths**: a per-connection
  **plan cache** with typed parameter slots and restartable operators, a **batch API** (C, C++,
  Python `executemany`), scans that decode straight into typed vectors, and **per-row-group
  totals** that answer `count`/`min`/`max`/`sum` without reading rows. Results on a million rows:
  time-series quarter summaries **53× faster than SQLite**, a report over a 48-column table
  **10.6× faster**, batched ingest **1.4× faster**, retention deletes **3.5× faster**, and SQLite's
  lead cut from **18× to 2.5× on bulk loading** and from **6.8× to 3.6× on key lookups**. A code
  review of my own batch path found a plan reused with the first row's values, fixed with a test
  that fails without the fix.
- **Versioned the on-disk record format** (8-byte to 4-byte variable-size entries: files a tenth
  smaller) with a backward-compatible migration: 2.0 files open unchanged, each table records its
  format, the old release refuses newer files cleanly, and `VACUUM` rewrites tables **in place**
  (lowest-free-page allocation, then truncating the free tail at a checkpoint): a million
  customers from 2.0, 200 MB to 162 MB in 4.6 s, checked at every one of 30,160 crash points.
- **Packaged it for four registries and three operating systems**: one amalgamated source file
  compiled into each package with the user's own toolchain (PyPI wheels for CPython 3.11–3.14
  via scikit-build-core and cibuildwheel, an npm package carrying Node-API addons prebuilt for
  five platforms, Rust crates with a `bundled` cc build, a Go module compiled by cgo), so
  nothing needs installing first; a GitHub Actions release workflow builds every wheel, addon
  and bundle (manylinux_2_28 for old-glibc Linux) and publishes through PyPI's trusted
  publishing, and CI tests every package as installed on Linux, macOS and Windows.
- Added **group commit** to the single-threaded server: each round of its event loop shares one
  log sync among every client's commit and holds every answer until that sync, so no client can
  observe a commit before it is durable; verified with crash tests in which unsynced sectors
  survive at random (recovery always keeps a prefix of the commits). With 16 clients: **4.8k
  synced commits/s, 4.4× a sync per commit and 8× SQLite** with 16 writer threads.
- Extended the wire protocol **without breaking compatibility**: a feature word after login
  announces a new batch message, so 2.2 clients still work with 2.1 servers and vice versa; large
  batches are split into bounded messages inside a savepoint to stay all-or-nothing.
- Wrote **case studies** of where the engine fits (telemetry, embedded dashboards, wide records)
  and where SQLite is the better choice (point lookups at scale, one-off bulk loads), from
  measured numbers.

## Keywords

C++20 · database internals · query optimization · vectorized execution · write-ahead logging ·
crash recovery · snapshot isolation · B+trees · hashing · columnar storage · cryptography
(X25519, ChaCha20-Poly1305, SCRAM) · network protocols · fuzzing (libFuzzer) · sanitizers (ASan,
UBSan) · differential testing · CMake · CI (GitHub Actions) · Python C API · Node-API · cgo ·
Rust FFI · MkDocs

## What to be ready to talk about

- **Why layouts?** Rows suit lookups and updates of whole rows; columns suit scans of a few
  columns of wide tables. Choosing per table, with the same SQL, is the project's idea; the
  benchmark shows where each wins.
- **How a commit survives a crash.** Pages go to the log as frames chained by checksums; the last
  frame marks the commit; the log is synced before COMMIT returns; recovery replays committed
  frames. The bug the model test found (a truncated log coming back in part after a crash) is a
  good story about why the restart is synced the way SQLite does it.
- **Serializable with one writer.** Snapshots for readers, one writer, and a writer whose snapshot
  is out of date is refused: that combination is serializable without locks per row.
- **Testing a database.** An oracle (SQLite), metamorphic relations (TLP), models, crash
  injection with a sector-level crash model, fuzzers, a privilege matrix in two modes.
- **A result that holds at scale.** In the analytics example app, a time-window dashboard query
  takes 8 ms at 100,000 and at 1,000,000 events (a zone map skips the old blocks), while a scan
  grows tenfold and SQLite with a B-tree index takes 15 ms.
- **Honest performance.** SQLite is faster at single-row operations; MapSQL's vectorized executor
  aggregates faster, and layouts and zone maps change what a query has to read. Profiling found
  whole-page decoding, re-parsing and node decoding as the costs, and fixed them.
- **Where the 53× comes from.** Events arrive in time order, so a zone map says which row groups
  a time range covers; for a group whose every row passes the filter, `count`, `max` and `sum`
  come from totals kept per group. Float sums are excluded on purpose: their result depends on
  the order of additions, and an answer must not depend on how a table is stored.
- **A migration that shrinks the file.** The first `VACUUM` grew a 200 MB file to 362 MB: the
  new copy went past the end before the old pages were freed. Allocating the lowest free page and
  writing a table twice fixed most of it, but the file still didn't shrink: catalog rows updated
  during the first copy had landed past the old end. A small test had passed; measuring a real
  million-row 2.0 file found it. Rewriting the catalog last fixed it, and the crash test covers
  the truncation.

## Links

- Code: https://github.com/Once-1296/Custom_SQL_Journey (tags `v2.0.0` and `v2.1.0`; the
  performance round and the format change are 2.1.0, branch `v2/part_12`)
- Documentation: https://once-1296.github.io/Custom_SQL_Journey/latest/
- Results: `docs/results/` (case studies, benchmarks, example apps, testing campaigns)
