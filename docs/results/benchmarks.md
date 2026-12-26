# Benchmarks

The master benchmark runs the same workloads on MapSQL (in its row, column and PAX layouts) and on
SQLite 3.55.0, each through its C API, at 10,000, 100,000 and 1,000,000 rows, and checks that every
engine computes the same answers (they did, at every size). Both engines sync every commit:
MapSQL syncs its write-ahead log, and SQLite runs in WAL mode with `synchronous = FULL`, which does
the same.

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
build/release/tests/mapsql_bench --suite wide --scales 100000,1000000
build/release/tests/mapsql_bench --suite timeseries --scales 1000000
```

These are the numbers after Part 12 (measured on 2026-12-27, not released yet); 2.0.0's are at
the end. [Case studies](case-studies.md) turns them into advice for each kind of application.

## Where MapSQL is faster

| At 1,000,000 rows | MapSQL | SQLite | |
|---|---:|---:|---:|
| A quarter's count, peak and energy (timeseries), queries/s | 3,200 (column) | 59.2 | **54×** |
| Revenue by region over a 48-column table (wide), rows/s | 24.6 M (column) · 10.1 M (hybrid) | 2.33 M | **10.5×** · 4.3× |
| Aggregate by group, rows scanned/s | 18.5 M (column) · 7.41 M (row) | 2.87 M | **6.4×** · 2.6× |
| A quarter's report by sensor (timeseries), queries/s | 79.7 (column) | 15.8 | **5.0×** |
| Average and alarms of a quarter (timeseries), queries/s | 266 (column) | 76.1 | **3.5×** |
| Retention: delete the oldest tenth (timeseries), rows/s | 3.44 M (row) | 980 k | **3.5×** |
| A time window with no index (a scan), queries/s | 91.0 (column) | 26.6 | **3.4×** |
| Commits, one row each (synced), per second | 1,600 | 757 | **2.1×** |
| Ingest, a batch of 1,000 events a commit (timeseries), rows/s | 578 k (row) | 410 k | **1.4×** |
| Filtered aggregate, rows scanned/s | 25.4 M (column) | 17.7 M | **1.4×** |

The column layout reads only the columns a query names, and the vectorized executor aggregates
whole column vectors at a time. Where a zone map shows that every row of a row group passes a
query's filters, `count`, `min`, `max` and the sums of integers and DECIMALs come from totals kept
for the group, without reading its rows. Deletes mark a row group's rows with one bitmap write,
and a commit waits for one `fdatasync` of the log.

## What layouts, zone maps, indexes and transactions buy

The same engine, with and without each feature: the speedups grow with the table.

| Feature (MapSQL) | 10,000 rows | 100,000 rows | 1,000,000 rows |
|---|---:|---:|---:|
| **Zone map** on the time: a 10-day window vs a scan (row layout) | 1.4× | 9.9× | **151×** |
| **B+tree index**: lookup by customer vs a scan (row layout) | 113× | 869× | **8,500×** |
| **Column layout** vs row: a scan of one column | 4.5× | 5.2× | **12.5×** |
| **Column layout** vs row: aggregate by group | 1.8× | 1.9× | **2.5×** |
| **Hybrid layout** vs row on the wide table: revenue by region | | 6.7× | **4.7×** |
| **One transaction** vs a commit per row: inserts | 58× | 62× | **90×** |

## Where SQLite is faster

SQLite is twenty years old and very well tuned. Its lead is on single rows, and it grows with the
table: both engines find a key in an index and then fetch the row, and MapSQL's fetch goes through
its row group's list of pages, which costs more page reads once the table is several times the
cache (64 MiB). On a small table a lookup by key is close: 422 k against 616 k a second at 10,000
rows.

| At 1,000,000 rows | MapSQL (best layout) | SQLite | SQLite's lead |
|---|---:|---:|---:|
| Bulk load, batches of 1,000 rows, rows/s | 418 k | 1.03 M | 2.5× |
| Lookup by primary key, queries/s | 81.0 k | 290 k | 3.6× |
| Lookup through a secondary index, queries/s | 125 k | 905 k | 7.2× |
| Range of 100 keys, queries/s | 21.4 k | 101 k | 4.7× |
| Update by key, rows/s | 17.4 k | 20.9 k | 1.2× |
| Time window (zone map vs SQLite's B-tree), queries/s | 5.7 k | 15.0 k | 2.6× |
| Delete a tenth, rows/s | 106 k | 139 k | 1.3× |
| Fetch an order's hot columns (wide), queries/s | 10.3 k | 275 k | 27× |

## What changed since 2.0.0

The same workloads at 1,000,000 rows, MapSQL's best layout, on the same machine:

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

## How it got here

The benchmark was written for 2.0 and profiled with callgrind. In Part 12 the work aimed at
SQLite's leads and at what MapSQL's design is for:

| Change | Effect |
|---|---|
| Prepared statements keep their plans, and their operators where those can start over | key lookups at 10,000 rows 182 k → 422 k/s |
| Scans decode straight into typed vectors; comparisons run in typed loops | aggregate by group 7.24 M → 18.5 M rows/s |
| Totals per row group for `count`, `min`, `max`, `sum` | a quarter's summary 54× SQLite's rate |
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

The tables after Part 12 (and [benchmark-part12.json](benchmark-part12.json), with seconds and
counts). At 10,000 rows the loads and "delete a tenth" are single operations of tens of
milliseconds, mostly one sync, and vary between runs for both engines; the bigger tables and the
repeated queries are steady.

--8<-- "docs/results/benchmark-part12.md"

### 2.0.0

The tables measured for the 2.0.0 release (and [benchmark-2.0.0.json](benchmark-2.0.0.json)):

--8<-- "docs/results/benchmark-2.0.0.md"
