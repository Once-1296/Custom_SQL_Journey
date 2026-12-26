# Part 12 benchmarks (in progress, not released)

Measured on 2026-12-26 with `mapsql_bench` (release build, files on NVMe, Intel Core i5-13450HX) at
commit 882ec65b, before the 64 MiB default cache (519a0a1b). Compare with
[the 2.0.0 numbers](../../docs/results/benchmark-2.0.0.md).

## Main suite

#### 10000 rows

| Workload | MapSQL row | MapSQL column | MapSQL pax | SQLite 3.55.0 |
|---|---:|---:|---:|---:|
| bulk load (one transaction) (rows/s) | 47.8k | 63.3k | 47.9k | 809.6k |
| insert, a commit each (commits/s) | 965.0 | 1.1k | 879.6 | 721.3 |
| insert, one commit for all (rows/s) | 90.2k | 59.9k | 80.3k | 232.6k |
| lookup by primary key (queries/s) | 428.5k | 430.9k | 403.6k | 763.8k |
| lookup, no index (scan) (queries/s) | 3.7k | 15.9k | 13.3k | 4.1k |
| lookup, with an index (queries/s) | 439.5k | 420.9k | 333.3k | 837.2k |
| range of 100 keys (queries/s) | 22.3k | 16.8k | 21.4k | 173.9k |
| update by key (rows/s) | 28.2k | 37.0k | 59.0k | 598.5k |
| aggregate by group (rows scanned/s) | 6.18M | 17.44M | 16.06M | 4.42M |
| filtered aggregate (rows scanned/s) | 11.90M | 22.66M | 20.24M | 22.46M |
| time window, no index (queries/s) | 2.1k | 6.8k | 5.5k | 4.2k |
| time window, zone map or index (queries/s) | 3.0k | 9.0k | 7.3k | 22.1k |
| delete a tenth (rows/s) | 67.3k | 30.5k | 8.3k | 7.6k |

Every engine gave the same answers: yes

#### 100000 rows

| Workload | MapSQL row | MapSQL column | MapSQL pax | SQLite 3.55.0 |
|---|---:|---:|---:|---:|
| bulk load (one transaction) (rows/s) | 105.8k | 54.6k | 94.9k | 608.6k |
| insert, a commit each (commits/s) | 1.7k | 1.5k | 903.1 | 770.2 |
| insert, one commit for all (rows/s) | 88.5k | 58.1k | 69.9k | 199.4k |
| lookup by primary key (queries/s) | 228.7k | 355.5k | 220.2k | 404.8k |
| lookup, no index (scan) (queries/s) | 155.5 | 1.9k | 215.7 | 318.5 |
| lookup, with an index (queries/s) | 313.1k | 299.4k | 277.6k | 948.5k |
| range of 100 keys (queries/s) | 24.4k | 16.4k | 22.8k | 122.8k |
| update by key (rows/s) | 20.3k | 20.5k | 34.3k | 23.8k |
| aggregate by group (rows scanned/s) | 7.62M | 18.32M | 10.03M | 3.30M |
| filtered aggregate (rows scanned/s) | 8.51M | 24.55M | 11.34M | 18.71M |
| time window, no index (queries/s) | 121.8 | 878.8 | 174.9 | 307.3 |
| time window, zone map or index (queries/s) | 2.0k | 7.7k | 4.6k | 15.4k |
| delete a tenth (rows/s) | 116.0k | 96.5k | 64.6k | 263.1k |

Every engine gave the same answers: yes

#### 1000000 rows

| Workload | MapSQL row | MapSQL column | MapSQL pax | SQLite 3.55.0 |
|---|---:|---:|---:|---:|
| bulk load (one transaction) (rows/s) | 98.4k | 57.0k | 87.7k | 1.05M |
| insert, a commit each (commits/s) | 1.6k | 1.6k | 1.7k | 720.7 |
| insert, one commit for all (rows/s) | 83.1k | 60.1k | 75.4k | 203.4k |
| lookup by primary key (queries/s) | 50.9k | 59.5k | 52.9k | 300.3k |
| lookup, no index (scan) (queries/s) | 15.4 | 115.9 | 21.6 | 25.6 |
| lookup, with an index (queries/s) | 71.6k | 69.8k | 72.1k | 683.0k |
| range of 100 keys (queries/s) | 18.5k | 12.5k | 17.1k | 106.4k |
| update by key (rows/s) | 13.1k | 10.1k | 11.1k | 20.5k |
| aggregate by group (rows scanned/s) | 7.93M | 16.13M | 10.10M | 2.87M |
| filtered aggregate (rows scanned/s) | 8.88M | 20.33M | 11.84M | 17.61M |
| time window, no index (queries/s) | 13.1 | 59.9 | 18.9 | 26.1 |
| time window, zone map or index (queries/s) | 1.8k | 5.4k | 3.1k | 14.8k |
| delete a tenth (rows/s) | 77.3k | 75.1k | 82.7k | 158.4k |

Every engine gave the same answers: yes

## Wide suite (`--suite wide`)
#### 100000 rows

| Workload | MapSQL row | MapSQL column | MapSQL hybrid | SQLite 3.55.0 |
|---|---:|---:|---:|---:|
| bulk load (one transaction) (rows/s) | 23.7k | 11.9k | 22.0k | 156.6k |
| fetch an order's hot columns (queries/s) | 88.2k | 78.0k | 102.2k | 404.1k |
| update an order's status (rows/s) | 16.2k | 5.0k | 12.6k | 65.9k |
| fetch a whole order (queries/s) | 45.7k | 10.6k | 43.2k | 322.7k |
| revenue by region (rows scanned/s) | 1.99M | 24.53M | 11.97M | 2.16M |
| revenue of shipped orders (rows scanned/s) | 1.97M | 26.40M | 12.56M | 3.73M |

Every engine gave the same answers: yes
#### 1000000 rows

| Workload | MapSQL row | MapSQL column | MapSQL hybrid | SQLite 3.55.0 |
|---|---:|---:|---:|---:|
| bulk load (one transaction) (rows/s) | 21.9k | 11.7k | 22.0k | 179.6k |
| fetch an order's hot columns (queries/s) | 5.1k | 5.7k | 6.2k | 295.7k |
| update an order's status (rows/s) | 13.3k | 3.4k | 6.6k | 59.7k |
| fetch a whole order (queries/s) | 5.7k | 3.9k | 5.6k | 235.0k |
| revenue by region (rows scanned/s) | 1.73M | 20.65M | 11.12M | 2.26M |
| revenue of shipped orders (rows scanned/s) | 1.71M | 22.01M | 11.49M | 4.51M |

**Disagreement**: MapSQL row gives 124717637.000000 for shipped revenue, SQLite 124760064.000000

**Disagreement**: MapSQL column gives 124704211.000000 for shipped revenue, SQLite 124760064.000000

**Disagreement**: MapSQL hybrid gives 124712753.000000 for shipped revenue, SQLite 124760064.000000

Every engine gave the same answers: NO


#### 1000000 rows

| Workload | MapSQL row | MapSQL column | MapSQL hybrid | SQLite 3.55.0 |
|---|---:|---:|---:|---:|
| bulk load (one transaction) (rows/s) | 19.6k | 11.5k | 22.4k | 175.0k |
| fetch an order's hot columns (queries/s) | 4.9k | 5.8k | 6.2k | 287.3k |
| update an order's status (rows/s) | 10.1k | 3.2k | 6.7k | 48.9k |
| fetch a whole order (queries/s) | 5.7k | 3.9k | 5.6k | 235.0k |
| revenue by region (rows scanned/s) | 1.71M | 21.02M | 11.19M | 2.25M |
| revenue of shipped orders (rows scanned/s) | 1.73M | 22.20M | 11.35M | 4.16M |

Every engine gave the same answers: yes

## Timeseries suite (`--suite timeseries`)

#### 1000000 rows

| Workload | MapSQL row | MapSQL column | SQLite 3.55.0 |
|---|---:|---:|---:|
| ingest, 1,000 events a commit (rows/s) | 165.8k | 98.8k | 362.8k |
| average of the last 1% (queries/s) | 1.5k | 3.8k | 2.0k |
| average and alarms of a quarter (queries/s) | 71.8 | 213.5 | 76.3 |
| a quarter's events, peak and energy (queries/s) | 2.2k | 3.4k | 59.8 |
| a quarter's report by sensor (queries/s) | 41.1 | 72.5 | 16.0 |
| retention: delete the oldest tenth (rows/s) | 3.99M | 2.16M | 2.75M |

Every engine gave the same answers: yes
