# Part 12 benchmarks (not released)

Measured on 2026-12-27 with `mapsql_bench` and a customer-load program (release build, files on
NVMe, Intel Core i5-13450HX, nothing else running) at commit 4196cdf7; the batch fix after it
(f1307420) changes none of these workloads. Compare with
[the 2.0.0 numbers](../../docs/results/benchmark-2.0.0.md).

## Main suite


#### 10000 rows

| Workload | MapSQL row | MapSQL column | MapSQL pax | SQLite 3.55.0 |
|---|---:|---:|---:|---:|
| bulk load (one transaction) (rows/s) | 184.4k | 116.0k | 92.6k | 1.20M |
| bulk load, batches of 1,000 (MapSQL's batch call) (rows/s) | 133.6k | 63.8k | 106.9k | 1.27M |
| insert, a commit each (commits/s) | 1.7k | 1.7k | 1.5k | 700.9 |
| insert, one commit for all (rows/s) | 64.5k | 82.4k | 114.8k | 179.7k |
| lookup by primary key (queries/s) | 411.8k | 421.1k | 469.1k | 577.1k |
| lookup, no index (scan) (queries/s) | 3.7k | 16.7k | 13.3k | 4.2k |
| lookup, with an index (queries/s) | 424.6k | 426.4k | 339.7k | 959.0k |
| range of 100 keys (queries/s) | 22.3k | 17.0k | 21.6k | 179.2k |
| update by key (rows/s) | 70.8k | 49.2k | 62.5k | 423.5k |
| aggregate by group (rows scanned/s) | 10.80M | 17.60M | 15.79M | 4.63M |
| filtered aggregate (rows scanned/s) | 12.59M | 22.07M | 19.94M | 23.49M |
| time window, no index (queries/s) | 2.1k | 6.8k | 5.2k | 4.2k |
| time window, zone map or index (queries/s) | 2.9k | 8.6k | 7.2k | 19.7k |
| delete a tenth (rows/s) | 101.0k | 91.8k | 102.2k | 147.0k |

Every engine gave the same answers: yes

#### 100000 rows

| Workload | MapSQL row | MapSQL column | MapSQL pax | SQLite 3.55.0 |
|---|---:|---:|---:|---:|
| bulk load (one transaction) (rows/s) | 190.4k | 114.6k | 163.1k | 388.6k |
| bulk load, batches of 1,000 (MapSQL's batch call) (rows/s) | 432.9k | 240.7k | 232.9k | 516.9k |
| insert, a commit each (commits/s) | 1.7k | 998.0 | 1.6k | 692.4 |
| insert, one commit for all (rows/s) | 68.9k | 64.4k | 72.0k | 191.6k |
| lookup by primary key (queries/s) | 265.2k | 286.6k | 283.0k | 369.2k |
| lookup, no index (scan) (queries/s) | 323.6 | 1.9k | 1.3k | 308.5 |
| lookup, with an index (queries/s) | 325.4k | 324.3k | 292.0k | 727.9k |
| range of 100 keys (queries/s) | 28.8k | 16.5k | 25.3k | 121.7k |
| update by key (rows/s) | 52.6k | 38.2k | 26.4k | 52.9k |
| aggregate by group (rows scanned/s) | 10.51M | 18.69M | 14.95M | 3.25M |
| filtered aggregate (rows scanned/s) | 12.13M | 24.20M | 20.70M | 18.23M |
| time window, no index (queries/s) | 173.2 | 853.3 | 654.8 | 279.8 |
| time window, zone map or index (queries/s) | 2.1k | 7.7k | 6.0k | 16.3k |
| delete a tenth (rows/s) | 147.0k | 114.8k | 161.1k | 96.0k |

Every engine gave the same answers: yes

#### 1000000 rows

| Workload | MapSQL row | MapSQL column | MapSQL pax | SQLite 3.55.0 |
|---|---:|---:|---:|---:|
| bulk load (one transaction) (rows/s) | 185.4k | 113.5k | 160.9k | 1.03M |
| bulk load, batches of 1,000 (MapSQL's batch call) (rows/s) | 420.9k | 247.1k | 320.0k | 1.06M |
| insert, a commit each (commits/s) | 1.5k | 1.5k | 1.6k | 701.4 |
| insert, one commit for all (rows/s) | 93.4k | 75.6k | 78.7k | 164.6k |
| lookup by primary key (queries/s) | 52.5k | 60.9k | 51.8k | 279.0k |
| lookup, no index (scan) (queries/s) | 14.2 | 179.6 | 19.3 | 24.8 |
| lookup, with an index (queries/s) | 70.5k | 69.1k | 70.5k | 683.5k |
| range of 100 keys (queries/s) | 18.8k | 12.8k | 18.0k | 103.5k |
| update by key (rows/s) | 10.8k | 10.7k | 19.0k | 27.6k |
| aggregate by group (rows scanned/s) | 7.55M | 18.30M | 9.84M | 2.84M |
| filtered aggregate (rows scanned/s) | 8.36M | 24.40M | 11.24M | 17.38M |
| time window, no index (queries/s) | 12.1 | 88.8 | 16.6 | 25.4 |
| time window, zone map or index (queries/s) | 1.8k | 5.5k | 3.3k | 14.8k |
| delete a tenth (rows/s) | 83.9k | 89.0k | 99.9k | 142.2k |

Every engine gave the same answers: yes

## Wide suite (`--suite wide`)


#### 100000 rows

| Workload | MapSQL row | MapSQL column | MapSQL hybrid | SQLite 3.55.0 |
|---|---:|---:|---:|---:|
| bulk load (one transaction) (rows/s) | 37.7k | 20.6k | 38.8k | 162.3k |
| fetch an order's hot columns (queries/s) | 92.6k | 85.4k | 110.2k | 380.7k |
| update an order's status (rows/s) | 18.3k | 6.0k | 17.8k | 29.5k |
| fetch a whole order (queries/s) | 43.5k | 12.1k | 43.4k | 306.3k |
| revenue by region (rows scanned/s) | 1.78M | 23.87M | 13.67M | 2.18M |
| revenue of shipped orders (rows scanned/s) | 1.76M | 24.83M | 13.99M | 3.62M |

Every engine gave the same answers: yes

#### 1000000 rows

| Workload | MapSQL row | MapSQL column | MapSQL hybrid | SQLite 3.55.0 |
|---|---:|---:|---:|---:|
| bulk load (one transaction) (rows/s) | 37.1k | 20.1k | 37.6k | 172.7k |
| fetch an order's hot columns (queries/s) | 4.9k | 5.8k | 6.2k | 263.2k |
| update an order's status (rows/s) | 13.8k | 3.5k | 5.9k | 15.6k |
| fetch a whole order (queries/s) | 5.6k | 3.7k | 5.5k | 231.6k |
| revenue by region (rows scanned/s) | 1.59M | 24.25M | 10.87M | 2.35M |
| revenue of shipped orders (rows scanned/s) | 1.58M | 26.01M | 11.08M | 4.34M |

Every engine gave the same answers: yes

## Timeseries suite (`--suite timeseries`)


#### 1000000 rows

| Workload | MapSQL row | MapSQL column | SQLite 3.55.0 |
|---|---:|---:|---:|
| ingest, 1,000 events a commit (rows/s) | 178.5k | 135.5k | 329.5k |
| ingest, a batch of 1,000 a commit (MapSQL's batch call) (rows/s) | 565.2k | 354.6k | 413.2k |
| average of the last 1% (queries/s) | 1.7k | 4.2k | 2.0k |
| average and alarms of a quarter (queries/s) | 91.3 | 267.2 | 75.2 |
| a quarter's events, peak and energy (queries/s) | 2.5k | 3.1k | 58.7 |
| a quarter's report by sensor (queries/s) | 45.8 | 77.4 | 15.8 |
| retention: delete the oldest tenth (rows/s) | 4.23M | 2.15M | 708.9k |

Every engine gave the same answers: yes

## Loading customers

Ten columns (id primary key, name, email, country, city, segment, signup, orders, lifetime
value, active). Bulk: one transaction; ingest: a commit every 1,000 rows; batches: MapSQL's
`mapsql_add_batch`/`mapsql_run_batch`, 1,000 rows a run. Sizes are the files after closing.

```text
sqlite bulk 1000000 rows: 0.96 s, 1036518 rows/s, 107798528 bytes (file 107798528 + log 0)
row bulk 1000000 rows: 5.47 s, 182658 rows/s, 181321728 bytes (file 181321728 + log 0)
row (batches) bulk 1000000 rows: 2.47 s, 404431 rows/s, 181321728 bytes (file 181321728 + log 0)
column bulk 1000000 rows: 9.31 s, 107447 rows/s, 188452864 bytes (file 188452864 + log 0)
column (batches) bulk 1000000 rows: 4.73 s, 211196 rows/s, 188452864 bytes (file 188452864 + log 0)
sqlite ingest 1000000 rows: 3.19 s, 313417 rows/s, 107798528 bytes (file 107798528 + log 0)
row ingest 1000000 rows: 6.32 s, 158173 rows/s, 181321728 bytes (file 181321728 + log 0)
row (batches) ingest 1000000 rows: 3.59 s, 278469 rows/s, 181321728 bytes (file 181321728 + log 0)
column ingest 1000000 rows: 10.59 s, 94411 rows/s, 188452864 bytes (file 188452864 + log 0)
column (batches) ingest 1000000 rows: 5.56 s, 179828 rows/s, 188452864 bytes (file 188452864 + log 0)
sqlite bulk 5000000 rows: 4.38 s, 1140637 rows/s, 551751680 bytes (file 551751680 + log 0)
row bulk 5000000 rows: 28.19 s, 177358 rows/s, 927551488 bytes (file 927551488 + log 0)
row (batches) bulk 5000000 rows: 14.15 s, 353414 rows/s, 927551488 bytes (file 927551488 + log 0)
column bulk 5000000 rows: 47.83 s, 104538 rows/s, 950669312 bytes (file 950669312 + log 0)
column (batches) bulk 5000000 rows: 24.93 s, 200565 rows/s, 950669312 bytes (file 950669312 + log 0)
sqlite ingest 5000000 rows: 15.51 s, 322338 rows/s, 551751680 bytes (file 551751680 + log 0)
row ingest 5000000 rows: 32.13 s, 155615 rows/s, 927551488 bytes (file 927551488 + log 0)
row (batches) ingest 5000000 rows: 18.15 s, 275434 rows/s, 927551488 bytes (file 927551488 + log 0)
column ingest 5000000 rows: 54.53 s, 91701 rows/s, 950669312 bytes (file 950669312 + log 0)
column (batches) ingest 5000000 rows: 29.21 s, 171147 rows/s, 950669312 bytes (file 950669312 + log 0)
```
