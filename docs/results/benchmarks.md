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

```bash
cmake --preset release && cmake --build --preset release
build/release/tests/mapsql_bench --scales 10000,100000,1000000 --json results.json
```

## Where MapSQL is faster

| At 1,000,000 rows | MapSQL | SQLite | |
|---|---:|---:|---:|
| Commits, one row each (synced), per second | 1,500 (row) · 1,700 (PAX) | 743 | **2.0–2.3×** |
| Aggregate by group, rows scanned per second | 7.24 M (column) · 5.79 M (row) | 2.86 M | **2.5×** · 2.0× |

MapSQL's vectorized executor aggregates whole batches of column vectors, and its column layout
reads only the columns a query names. Its commits write the changed pages to the log and wait for
one `fdatasync`.

## What layouts, zone maps, indexes and transactions buy

The same engine, with and without each feature: the speedups grow with the table.

| Feature (MapSQL) | 10,000 rows | 100,000 rows | 1,000,000 rows |
|---|---:|---:|---:|
| **Zone map** on the time: a 10-day window vs a scan (row layout) | 1.4× | 13× | **141×** |
| **B+tree index**: lookup by customer vs a scan (row layout) | 51× | 536× | **2,308×** |
| **Column layout** vs row: a scan of one column | 1.2× | 2.2× | **2.0×** |
| **Column layout** vs row: aggregate by group | 1.1× | 1.4× | **1.25×** |
| **One transaction** vs a commit per row: inserts | 66× | 40× | **30×** |

## Where SQLite is faster

SQLite is twenty years old and very well tuned; MapSQL 2.0 is new. Its single-row path (parse
cache, bind, plan, vectorized execution of one row) costs microseconds where SQLite's costs a
fraction of one, and it reads pages through a buffer pool that checks a checksum on each.

| At 1,000,000 rows | MapSQL (best layout) | SQLite | SQLite's lead |
|---|---:|---:|---:|
| Bulk load in one transaction, rows/s | 54.1 k | 983 k | 18× |
| Lookup by primary key, queries/s | 44.5 k | 303 k | 6.8× |
| Lookup through a secondary index, queries/s | 33.1 k | 802 k | 24× |
| Range of 100 keys, queries/s | 16.7 k | 108 k | 6.5× |
| Update by key, rows/s | 13.7 k | 103 k | 7.5× |
| Filtered aggregate, rows/s | 7.27 M | 17.7 M | 2.4× |
| Time window (zone map vs SQLite's B-tree), queries/s | 1.4 k | 15.0 k | 11× |
| Delete a tenth, rows/s | 60.6 k | 152.5 k | 2.5× |

## How it got here

The benchmark was written for 2.0 and profiled with callgrind. What it found, and the fixes, at
20,000 rows unless noted:

| Found | Fixed | Effect |
|---|---|---|
| Column pages decoded whole for every scan (41% of the time) | Read one column, or one value, straight from the page | column-layout aggregates 2.46M → 6.88M rows/s (2.8×); the column layout now beats the row layout |
| Every run of a prepared statement parsed its SQL again | A cache of 64 parse trees per connection | key lookups 31k → 68k/s |
| B+tree reads decoded every node on the way | Search pages in place; insert and erase in place when a leaf has room | key lookups 68k → 159k/s; updates 12k → 25k/s |
| A row lookup walked its row group's page chain (100,000 rows) | A directory per finished row group | key lookups 27.5k → 107k/s at 100,000 rows |
| `fsync` on every commit | `fdatasync`, as SQLite does | synced commits ≈ 750 → 1,500/s at 100,000 rows and more (at 10,000 rows they stay near 800/s) |
| Software CRC-32C on every page read | The CPU's crc32 instruction | +22% to +50% on reads at 1,000,000 rows |

## Every number

The full tables (and [benchmark-2.0.0.json](benchmark-2.0.0.json), with seconds and counts):

--8<-- "docs/results/benchmark-2.0.0.md"
