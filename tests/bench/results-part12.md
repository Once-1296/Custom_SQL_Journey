# Part 12 benchmarks (released as 2.1.0)

Measured on 2026-12-27 with `mapsql_bench` and a customer-load program (release build, files on
NVMe, Intel Core i5-13450HX, nothing else running) at commit 3366b14e, after the compact records.
Compare with [the 2.0.0 numbers](../../docs/results/benchmark-2.0.0.md).

At 10,000 rows the loads and "delete a tenth" are single operations of tens of milliseconds,
mostly one sync, and vary between runs for both engines (SQLite's bulk load measured 1.28 M,
561 k and 598 k rows/s in three runs; its delete of a tenth 10.7 k to 17.8 k, and 147 k in an
earlier run). The bigger tables and the repeated queries are steady.

## Main suite

#### 10000 rows

| Workload | MapSQL row | MapSQL column | MapSQL pax | SQLite 3.55.0 |
|---|---:|---:|---:|---:|
| bulk load (one transaction) (rows/s) | 87.4k | 87.8k | 69.9k | 1.28M |
| bulk load, batches of 1,000 (MapSQL's batch call) (rows/s) | 184.8k | 173.8k | 83.8k | 1.30M |
| insert, a commit each (commits/s) | 1.7k | 1.7k | 1.7k | 746.1 |
| insert, one commit for all (rows/s) | 99.2k | 82.0k | 91.8k | 179.8k |
| lookup by primary key (queries/s) | 422.2k | 434.1k | 442.9k | 615.8k |
| lookup, no index (scan) (queries/s) | 3.7k | 16.7k | 13.1k | 4.3k |
| lookup, with an index (queries/s) | 416.7k | 414.3k | 357.4k | 647.1k |
| range of 100 keys (queries/s) | 22.5k | 16.9k | 21.2k | 182.1k |
| update by key (rows/s) | 71.3k | 49.9k | 65.1k | 405.6k |
| aggregate by group (rows scanned/s) | 10.06M | 17.83M | 15.23M | 4.62M |
| filtered aggregate (rows scanned/s) | 11.39M | 22.58M | 19.77M | 23.81M |
| time window, no index (queries/s) | 2.1k | 6.8k | 5.3k | 4.2k |
| time window, zone map or index (queries/s) | 3.0k | 9.4k | 7.6k | 20.3k |
| delete a tenth (rows/s) | 96.0k | 16.9k | 102.0k | 10.7k |

Every engine gave the same answers: yes

#### 100000 rows

| Workload | MapSQL row | MapSQL column | MapSQL pax | SQLite 3.55.0 |
|---|---:|---:|---:|---:|
| bulk load (one transaction) (rows/s) | 193.0k | 113.0k | 163.1k | 480.3k |
| bulk load, batches of 1,000 (MapSQL's batch call) (rows/s) | 431.8k | 228.3k | 318.1k | 1.19M |
| insert, a commit each (commits/s) | 1.7k | 1.6k | 1.7k | 804.8 |
| insert, one commit for all (rows/s) | 105.6k | 72.6k | 85.3k | 179.1k |
| lookup by primary key (queries/s) | 354.2k | 300.1k | 326.8k | 395.9k |
| lookup, no index (scan) (queries/s) | 365.5 | 1.9k | 1.4k | 319.6 |
| lookup, with an index (queries/s) | 317.6k | 307.1k | 316.5k | 908.1k |
| range of 100 keys (queries/s) | 28.9k | 16.5k | 22.4k | 125.2k |
| update by key (rows/s) | 31.5k | 37.7k | 26.5k | 83.3k |
| aggregate by group (rows scanned/s) | 9.98M | 19.00M | 17.48M | 3.29M |
| filtered aggregate (rows scanned/s) | 11.75M | 25.18M | 23.21M | 18.21M |
| time window, no index (queries/s) | 233.5 | 878.6 | 720.9 | 294.2 |
| time window, zone map or index (queries/s) | 2.3k | 7.6k | 6.5k | 14.9k |
| delete a tenth (rows/s) | 145.6k | 101.5k | 163.9k | 70.1k |

Every engine gave the same answers: yes

#### 1000000 rows

| Workload | MapSQL row | MapSQL column | MapSQL pax | SQLite 3.55.0 |
|---|---:|---:|---:|---:|
| bulk load (one transaction) (rows/s) | 185.3k | 112.3k | 161.6k | 1.04M |
| bulk load, batches of 1,000 (MapSQL's batch call) (rows/s) | 418.2k | 249.0k | 335.6k | 1.03M |
| insert, a commit each (commits/s) | 1.6k | 1.6k | 1.5k | 757.4 |
| insert, one commit for all (rows/s) | 143.8k | 210.9k | 118.0k | 194.7k |
| lookup by primary key (queries/s) | 81.0k | 63.9k | 53.8k | 289.7k |
| lookup, no index (scan) (queries/s) | 14.7 | 183.3 | 20.0 | 26.1 |
| lookup, with an index (queries/s) | 125.2k | 70.6k | 69.1k | 905.3k |
| range of 100 keys (queries/s) | 21.4k | 12.9k | 18.2k | 101.0k |
| update by key (rows/s) | 17.4k | 8.8k | 16.9k | 20.9k |
| aggregate by group (rows scanned/s) | 7.41M | 18.49M | 10.24M | 2.87M |
| filtered aggregate (rows scanned/s) | 8.06M | 25.43M | 11.73M | 17.69M |
| time window, no index (queries/s) | 12.6 | 91.0 | 17.5 | 26.6 |
| time window, zone map or index (queries/s) | 1.9k | 5.7k | 3.5k | 15.0k |
| delete a tenth (rows/s) | 97.1k | 94.9k | 105.5k | 139.4k |

Every engine gave the same answers: yes

## Wide suite (`--suite wide`)

#### 100000 rows

| Workload | MapSQL row | MapSQL column | MapSQL hybrid | SQLite 3.55.0 |
|---|---:|---:|---:|---:|
| bulk load (one transaction) (rows/s) | 39.2k | 19.9k | 38.1k | 155.9k |
| fetch an order's hot columns (queries/s) | 94.1k | 81.4k | 110.4k | 386.3k |
| update an order's status (rows/s) | 21.3k | 4.7k | 18.7k | 17.4k |
| fetch a whole order (queries/s) | 45.2k | 12.3k | 43.7k | 319.8k |
| revenue by region (rows scanned/s) | 1.95M | 23.69M | 13.02M | 2.27M |
| revenue of shipped orders (rows scanned/s) | 1.93M | 24.14M | 13.44M | 3.93M |

Every engine gave the same answers: yes

#### 1000000 rows

| Workload | MapSQL row | MapSQL column | MapSQL hybrid | SQLite 3.55.0 |
|---|---:|---:|---:|---:|
| bulk load (one transaction) (rows/s) | 39.6k | 20.4k | 38.9k | 172.9k |
| fetch an order's hot columns (queries/s) | 10.3k | 5.7k | 6.2k | 274.9k |
| update an order's status (rows/s) | 13.4k | 3.2k | 6.1k | 70.3k |
| fetch a whole order (queries/s) | 9.9k | 3.7k | 5.5k | 228.9k |
| revenue by region (rows scanned/s) | 2.14M | 24.57M | 10.10M | 2.33M |
| revenue of shipped orders (rows scanned/s) | 2.12M | 25.86M | 10.35M | 4.35M |

Every engine gave the same answers: yes

## Timeseries suite (`--suite timeseries`)

#### 1000000 rows

| Workload | MapSQL row | MapSQL column | SQLite 3.55.0 |
|---|---:|---:|---:|
| ingest, 1,000 events a commit (rows/s) | 180.2k | 137.2k | 334.4k |
| ingest, a batch of 1,000 a commit (MapSQL's batch call) (rows/s) | 578.3k | 393.8k | 410.1k |
| average of the last 1% (queries/s) | 1.7k | 4.3k | 2.0k |
| average and alarms of a quarter (queries/s) | 89.5 | 265.8 | 76.1 |
| a quarter's events, peak and energy (queries/s) | 2.4k | 3.2k | 59.2 |
| a quarter's report by sensor (queries/s) | 46.8 | 79.7 | 15.8 |
| retention: delete the oldest tenth (rows/s) | 3.44M | 2.17M | 980.1k |

Every engine gave the same answers: yes

## Loading customers

Ten columns (id primary key, name, email, country, city, segment, signup, orders, lifetime
value, active). Bulk: one transaction; ingest: a commit every 1,000 rows; batches: MapSQL's
`mapsql_add_batch`/`mapsql_run_batch`, 1,000 rows a run. Sizes are the files after closing.
Before the compact records, the row layout's files were 181,321,728 bytes (1 M) and 927,551,488
(5 M); the column layout's don't change (its pages hold no records).

```text
sqlite bulk 1000000 rows: 0.93 s, 1077872 rows/s, 107798528 bytes (file 107798528 + log 0)
row bulk 1000000 rows: 5.25 s, 190651 rows/s, 162418688 bytes (file 162418688 + log 0)
row (batches) bulk 1000000 rows: 2.56 s, 390240 rows/s, 162418688 bytes (file 162418688 + log 0)
column bulk 1000000 rows: 8.97 s, 111473 rows/s, 188452864 bytes (file 188452864 + log 0)
column (batches) bulk 1000000 rows: 4.39 s, 227539 rows/s, 188452864 bytes (file 188452864 + log 0)
sqlite ingest 1000000 rows: 3.34 s, 299580 rows/s, 107798528 bytes (file 107798528 + log 0)
row ingest 1000000 rows: 6.30 s, 158756 rows/s, 162418688 bytes (file 162418688 + log 0)
row (batches) ingest 1000000 rows: 3.33 s, 300113 rows/s, 162418688 bytes (file 162418688 + log 0)
column ingest 1000000 rows: 10.34 s, 96692 rows/s, 188452864 bytes (file 188452864 + log 0)
column (batches) ingest 1000000 rows: 5.48 s, 182638 rows/s, 188452864 bytes (file 188452864 + log 0)
sqlite bulk 5000000 rows: 4.28 s, 1168364 rows/s, 551751680 bytes (file 551751680 + log 0)
row bulk 5000000 rows: 27.79 s, 179903 rows/s, 820645888 bytes (file 820645888 + log 0)
row (batches) bulk 5000000 rows: 14.28 s, 350059 rows/s, 820645888 bytes (file 820645888 + log 0)
column bulk 5000000 rows: 47.09 s, 106184 rows/s, 950669312 bytes (file 950669312 + log 0)
column (batches) bulk 5000000 rows: 25.74 s, 194251 rows/s, 950669312 bytes (file 950669312 + log 0)
sqlite ingest 5000000 rows: 14.60 s, 342459 rows/s, 551751680 bytes (file 551751680 + log 0)
row ingest 5000000 rows: 31.57 s, 158356 rows/s, 820645888 bytes (file 820645888 + log 0)
row (batches) ingest 5000000 rows: 17.59 s, 284261 rows/s, 820645888 bytes (file 820645888 + log 0)
column ingest 5000000 rows: 53.47 s, 93514 rows/s, 950669312 bytes (file 950669312 + log 0)
column (batches) ingest 5000000 rows: 28.31 s, 176593 rows/s, 950669312 bytes (file 950669312 + log 0)
```

## Moving a 2.0 file to compact records

A million customers loaded by the 2.0.0 release (row layout, one transaction), then `VACUUM` in
the shell built from this commit:

```text
before: 199,991,296 bytes (2.0's wide records)
VACUUM: 4.61 s
after:  162,435,072 bytes, the same answers (count, sums, distinct emails, a lookup)
```
