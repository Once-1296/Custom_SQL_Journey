# Benchmarks

The master benchmark runs the same workloads on MapSQL (in its row, column and PAX layouts), on
SQLite 3.55.0 and, since 3.0, on DuckDB 2.0.1 and PostgreSQL 18.7 at 1 core and at 16, each
through its C API, and checks that every engine computes the same answers (they did, at every
size). Every engine syncs every commit: MapSQL syncs its write-ahead log, and SQLite runs in WAL
mode with `synchronous = FULL`, which does the same. 3.0 also measured real data (a social
network, Super User's dump, TPC-H) and each binding against its language's SQLite: see
**[the 3.0.0 results](benchmark-3.0.0.md)**.

**Machine**: an Intel Core i5-13450HX (16 threads), files on a Samsung NVMe SSD (ext4), Linux;
nothing else running. **Build**: `cmake --preset release` (GCC, `-O2`). **The table**: `sales`,
ten columns (ids, two short texts, quantities, prices, a time and a 40-character note), with a
primary key; rows arrive in time order.

Two more suites came with Part 12: **wide**, a 48-column orders table whose eight hot columns
are read and changed by key while reports scan two of them (the layout map's case: row, column,
and a hybrid layout with the hot columns in a group of their own), and **timeseries**, events
arriving in time order with windows, summaries and retention. SQLite gets an ordinary index
wherever MapSQL gets a zone map.

```bash
cmake --preset release && cmake --build --preset release
build/release/tests/mapsql_bench --scales 10000,100000,1000000 --json results.json
# with DuckDB and PostgreSQL too (DuckDB's library and libpq installed):
cmake --preset bench && cmake --build --preset bench && build/bench/tests/mapsql_bench
build/release/tests/mapsql_bench --suite wide --scales 100000,1000000
build/release/tests/mapsql_bench --suite timeseries --scales 1000000
```

These are the numbers for 3.0.0 (measured on 2026-12-31 on an idle machine, at 100,000 and
1,000,000 rows, the wide suite at 100,000), with 2.2's server benchmark
([through a server](#through-a-server)); 2.1.0's and 2.0.0's are at the end. [Case studies](case-studies.md) turns them into advice for each kind of application.

## At a glance

<!-- chart versus -->

The column layout reads only the columns a query names, and the vectorized executor aggregates
whole column vectors at a time. Where a zone map shows that every row of a row group passes a
query's filters, `count`, `min`, `max` and the sums of integers and DECIMALs come from totals kept
for the group, without reading its rows. Deletes mark a row group's rows with one bitmap write,
and a commit waits for one `fdatasync` of the log.

SQLite is twenty years old and very well tuned. In 3.0 MapSQL is level with it on single rows at a
million (lookups through an index 916 k against 897 k a second, by key 413 k against 440 k with
SQLite's `INTEGER PRIMARY KEY`), and ahead on commits. SQLite's lead is now on loading: 1.2M rows
a second in one transaction against MapSQL's 310 k (601 k in batches), and on a range of keys
(1.6×). Against DuckDB and PostgreSQL, see [the 3.0.0 results](benchmark-3.0.0.md#against-every-rival).

## What layouts, zone maps, indexes and transactions buy

The same engine, with and without each feature: the speedups grow with the table.

<!-- chart features -->

## Every layout, suite by suite

Each dot is one layout's rate as a multiple of SQLite's: right of the line, MapSQL is faster.
Where the dots spread, the layout decides; where they sit together, it doesn't matter.

<!-- chart layouts-main -->

<!-- chart layouts-wide -->

<!-- chart layouts-timeseries -->

## Through a server

`mapsql_server_bench` (2.2) runs a real `mapsqld` in the process and clients over its encrypted
protocol, on the same disk. Each client commits one row per statement, each commit synced before
its answer. With **group commit** the server syncs once for every commit of a round of its loop,
so more clients means more commits per sync; with a sync per commit (2.1's server), more clients
only take turns. SQLite has no server, so its row is the embedded reference: a thread per client,
each with its own connection to one file, its writers taking turns at a sync each.

```bash
build/release/tests/mapsql_server_bench --seconds 5 --clients 1,4,16 --rows 100000
```

<!-- chart server-commits -->

Loading 100,000 rows through a server: one round trip per row, in batches of 1,000 that cross as
one Batch message each and run as one statement there, and those batches against a server from
before 2.2 (which has no Batch message, so the client sends a statement per row inside a
savepoint). Across runs the batches were 4 to 6 times the per-row fallback; the embedded batch
is the ceiling, with no network or encryption in the way.

<!-- chart server-loading -->

## What changed in 3.0

<!-- chart progress -->

v3 was a speed and footprint version: profiling first (instruction counts under Cachegrind, in CI
since), then in-place updates, batched index fetches, a one-pointer `Status`, parallel scans,
joins, aggregates and top-N, B+tree entries that keep their row ID once (27 → 19 bytes),
allocations out of the hot paths, a planner that decorrelates subqueries and orders joins, and
faster commits through a server. Against 2.2.0, at 1,000,000 rows (wide: 100,000): **73 of 74
workloads faster by more than 5%, none slower, median 1.70×**; lookups through an index 7.5–12.9×,
column aggregates 6.8–9.4×, updates by key 3.2–5.7×. [The 3.0.0 results](benchmark-3.0.0.md#against-220)
have every workload.

## What changed in 2.1

From 2.0.0 to 2.1.0, the same workloads at 1,000,000 rows, MapSQL's best layout, on the same machine:

| | 2.0.0 | Now | |
|---|---:|---:|---:|
| Bulk load, rows/s | 54.1 k | 418 k (batches) · 185 k (one statement a row) | **7.7×** |
| Lookup by primary key, queries/s | 44.5 k | 81.0 k | 1.8× |
| Lookup through a secondary index, queries/s | 33.1 k | 125 k | 3.8× |
| Aggregate by group, rows/s | 7.24 M | 18.5 M | 2.6× |
| Filtered aggregate, rows/s | 7.27 M | 25.4 M | 3.5× |
| Time window with a zone map, queries/s | 1.4 k | 5.7 k | 4.1× |
| Delete a tenth, rows/s | 60.6 k | 106 k | 1.7× |
| A million customers' file (ten columns, row layout) | 200 MB | 162 MB | −19% |

SQLite's lead on bulk loading went from 18× to 2.5×, on lookups by key from 6.8× to 3.6×, and on
filtered aggregates (2.4× in 2.0) to MapSQL's favour.

## How 2.x got there

The benchmark was written for 2.0 and profiled with callgrind. In Part 12 the work aimed at
SQLite's leads and at what MapSQL's design is for:

| Change | Effect |
|---|---|
| Prepared statements keep their plans, and their operators where those can start over | key lookups at 10,000 rows 182 k → 422 k/s |
| Scans decode straight into typed vectors; comparisons run in typed loops | aggregate by group 7.24 M → 18.5 M rows/s |
| Totals per row group for `count`, `min`, `max`, `sum` | a quarter's summary 53× SQLite's rate |
| An index applies the equality it finds, so the scan doesn't check it again | counts and lookups read no more rows than they need |
| Deletes in batches, one bitmap write per row group | delete a tenth 60.6 k → 106 k rows/s; retention 3.5× SQLite |
| Batches (`mapsql_add_batch`), in-order B+tree appends, in-place column-page appends, one check per row | bulk load 54.1 k → 418 k rows/s |
| Compact records (4-byte entries) | a million customers 181 → 162 MB; the row layout's lookups 52.5 k → 81.0 k/s, more of the table fitting in the cache |

Before 2.0, at 20,000 rows unless noted:

| Found | Fixed | Effect |
|---|---|---|
| Column pages decoded whole for every scan (41% of the time) | Read one column, or one value, straight from the page | column-layout aggregates 2.46M → 6.88M rows/s (2.8×); the column layout now beats the row layout |
| Every run of a prepared statement parsed its SQL again | A cache of 64 parse trees per connection | key lookups 31k → 68k/s |
| B+tree reads decoded every node on the way | Search pages in place; insert and erase in place when a leaf has room | key lookups 68k → 159k/s; updates 12k → 25k/s |
| A row lookup walked its row group's page chain (100,000 rows) | A directory per finished row group | key lookups 27.5k → 107k/s at 100,000 rows |
| `fsync` on every commit | `fdatasync`, as SQLite does | synced commits ≈ 750 → 1,500/s at 100,000 rows and more (at 10,000 rows they stay near 800/s) |
| Software CRC-32C on every page read | The CPU's crc32 instruction | +22% to +50% on reads at 1,000,000 rows |

## Every number

3.0.0's tables, with the rivals and the real data, are on [their own page](benchmark-3.0.0.md)
(and [benchmark-3.0.0.json](benchmark-3.0.0.json)). Below, the tables for 2.1.0 (and
[benchmark-2.1.0.json](benchmark-2.1.0.json), with seconds and counts). At 10,000 rows the loads and "delete a tenth" are single operations of tens of
milliseconds, mostly one sync, and vary between runs for both engines; the bigger tables and the
repeated queries are steady.

--8<-- "docs/results/benchmark-2.1.0.md"

### 2.0.0

The tables measured for the 2.0.0 release (and [benchmark-2.0.0.json](benchmark-2.0.0.json)):

--8<-- "docs/results/benchmark-2.0.0.md"
