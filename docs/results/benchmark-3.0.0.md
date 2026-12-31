# Benchmark results: 3.0.0

The numbers for MapSQL 3.0.0, measured on 2026-12-31 and 2027-01-01 on an idle machine, after v3's
speed work. They cover the synthetic suites against MapSQL 2.2.0 and four rivals, three real
datasets (a social network at two sizes and Super User's public dump), TPC-H, and each language
binding against that language's SQLite library. [Benchmarks](benchmarks.md) has the charts and
how to run each suite; [the raw results](https://github.com/Once-1296/Custom_SQL_Journey/tree/main/docs/results/realdata-3.0.0)
are beside this page.

**Machine**: Intel Core i5-13450HX (16 threads), 31 GB, Samsung NVMe SSD (ext4), Linux 7.3.
**Builds**: release (GCC 16, `-O2`). **Rivals**: SQLite 3.55.0 (WAL, `synchronous = FULL`),
DuckDB 2.0.1 and PostgreSQL 18.7 (a local cluster over a Unix socket, `shared_buffers=4GB`), the
last two at 1 core and at 16. Every engine syncs every commit. Every answer was checked against
SQLite's (or DuckDB's, for a query SQLite didn't finish); every MapSQL answer matched.

## What v3 set out to do, and where it landed

The goals for v3 were: faster than every rival on social-media-style workloads; within 2× of the
best of SQLite and PostgreSQL at the same core count everywhere else, with every query
finishing; warehouse analytics may be conceded to DuckDB.

| Goal | Result |
|---|---|
| Faster than 2.2 | **73 of 74** synthetic workloads faster by more than 5%, none slower; median **1.70×**, best **12.9×** (column lookups through an index) |
| Win social workloads | **Partly.** Fastest of five engines on the home feed (7× PostgreSQL, 10× SQLite at 3× scale), timelines, who to follow, trending tags and most reads at 16 cores; 16 of 36 query × core pairs at 3× scale, 19 of 36 at 1×. Behind on the small single-row reads at 1 core (1.1–1.3× SQLite), a tag's latest posts at 3× scale (2.4× SQLite), and writes against PostgreSQL (1.1–1.5×) |
| Within 2× of SQLite and PostgreSQL elsewhere | **Nearly.** Every TPC-H query finishes, all 22 within 2× at scale 1 on 1 and 16 cores (most ahead); at scale 10, all but Q19 at 16 cores. Five synthetic workloads miss: main bulk load (one transaction) (5.3×); main bulk load, batches of 1,000 (MapSQL's batch call) (2.8×); main delete a tenth (4.8×); wide bulk load (one transaction) (2.6×); wide fetch a whole order (2.8×) |
| Concede warehouse analytics | DuckDB is faster on nearly every TPC-H query (up to 21×) and wins the full scans at 16 cores, as expected |
| Bindings stay ahead of their language's SQLite | Python, Go, Rust and C++ ahead on every query but one; Node 13% behind on lookups by key |

The gaps that remain, and the plans for them, are in
[`plans/v4.0.md`](https://github.com/Once-1296/Custom_SQL_Journey/blob/main/plans/v4.0.md).

## Against 2.2.0

MapSQL's layouts at 1,000,000 rows (wide: 100,000), the better of two rounds, against 2.2.0's
measured with the same driver (n=74, median 1.70×, faster by >5%: 73, slower by >5%: 0, best 12.88×, worst 1.03×).

??? note "Every workload, against 2.2.0"

    | Suite | Workload | Layout | 2.2.0 | 3.0.0 | Change |
    |---|---|---|---:|---:|---:|
    | main | lookup, with an index | column | 71.1k | 916.2k | 12.88× |
    | main | lookup, with an index | pax | 72.8k | 888.5k | 12.20× |
    | main | filtered aggregate | column | 25.45M | 239.69M | 9.42× |
    | main | lookup, with an index | row | 121.4k | 914.5k | 7.53× |
    | main | time window, no index | column | 95.6 | 699.0 | 7.31× |
    | main | range of 100 keys | column | 13.0k | 94.4k | 7.28× |
    | main | aggregate by group | column | 19.36M | 131.49M | 6.79× |
    | main | lookup by primary key | column | 65.9k | 412.6k | 6.26× |
    | main | update by key | row | 14.5k | 82.0k | 5.67× |
    | wide | fetch an order's hot columns | hybrid | 113.9k | 555.3k | 4.87× |
    | wide | revenue by region | column | 24.65M | 119.81M | 4.86× |
    | main | update by key | pax | 15.5k | 70.7k | 4.55× |
    | wide | revenue of shipped orders | column | 25.92M | 107.64M | 4.15× |
    | main | range of 100 keys | pax | 18.6k | 76.9k | 4.13× |
    | timeseries | retention: delete the oldest tenth | row | 1.10M | 4.30M | 3.92× |
    | main | lookup by primary key | pax | 56.2k | 216.0k | 3.84× |
    | main | range of 100 keys | row | 22.1k | 80.7k | 3.65× |
    | wide | fetch an order's hot columns | row | 96.3k | 348.2k | 3.62× |
    | wide | fetch an order's hot columns | column | 91.0k | 316.0k | 3.47× |
    | main | update by key | column | 9.9k | 32.0k | 3.22× |
    | wide | fetch a whole order | row | 46.1k | 144.9k | 3.15× |
    | wide | fetch a whole order | hybrid | 45.4k | 131.7k | 2.90× |
    | main | lookup by primary key | row | 82.7k | 232.1k | 2.81× |
    | wide | update an order's status | hybrid | 19.1k | 53.0k | 2.78× |
    | main | time window, zone map or index | column | 5.8k | 14.5k | 2.52× |
    | main | time window, zone map or index | row | 2.0k | 4.8k | 2.46× |
    | timeseries | a quarter's report by sensor | column | 82.1 | 194.6 | 2.37× |
    | main | insert, one commit for all | row | 85.0k | 192.3k | 2.26× |
    | main | time window, zone map or index | pax | 3.5k | 7.8k | 2.21× |
    | main | delete a tenth | pax | 103.2k | 213.2k | 2.06× |
    | main | aggregate by group | pax | 9.90M | 19.87M | 2.01× |
    | wide | bulk load (one transaction) | row | 38.6k | 76.4k | 1.98× |
    | main | insert, one commit for all | pax | 82.1k | 158.7k | 1.93× |
    | wide | bulk load (one transaction) | hybrid | 38.1k | 69.4k | 1.82× |
    | main | bulk load (one transaction) | row | 173.0k | 309.6k | 1.79× |
    | wide | fetch a whole order | column | 13.1k | 23.4k | 1.79× |
    | main | delete a tenth | column | 89.0k | 153.4k | 1.72× |
    | main | delete a tenth | row | 102.6k | 171.3k | 1.67× |
    | main | bulk load (one transaction) | pax | 159.4k | 264.1k | 1.66× |
    | wide | revenue by region | row | 1.91M | 3.13M | 1.64× |
    | wide | revenue of shipped orders | row | 1.90M | 2.95M | 1.55× |
    | main | bulk load (one transaction) | column | 110.0k | 168.3k | 1.53× |
    | main | filtered aggregate | pax | 11.36M | 17.33M | 1.53× |
    | main | time window, no index | pax | 17.0 | 25.7 | 1.51× |
    | main | aggregate by group | row | 7.32M | 10.90M | 1.49× |
    | timeseries | a quarter's report by sensor | row | 47.6 | 70.6 | 1.48× |
    | wide | update an order's status | column | 6.6k | 9.8k | 1.48× |
    | timeseries | a quarter's events, peak and energy | column | 3.1k | 4.5k | 1.48× |
    | wide | bulk load (one transaction) | column | 20.6k | 30.1k | 1.47× |
    | main | bulk load, batches of 1,000 (MapSQL's batch call) | row | 410.1k | 600.8k | 1.46× |
    | main | lookup, no index (scan) | pax | 19.4 | 28.3 | 1.46× |
    | main | insert, one commit for all | column | 81.2k | 116.2k | 1.43× |
    | main | bulk load, batches of 1,000 (MapSQL's batch call) | column | 237.7k | 339.3k | 1.43× |
    | main | bulk load, batches of 1,000 (MapSQL's batch call) | pax | 318.5k | 446.6k | 1.40× |
    | main | lookup, no index (scan) | row | 14.6 | 20.2 | 1.39× |
    | main | insert, a commit each | column | 1.3k | 1.8k | 1.38× |
    | main | insert, a commit each | pax | 1.3k | 1.8k | 1.38× |
    | wide | revenue by region | hybrid | 13.27M | 18.21M | 1.37× |
    | timeseries | average of the last 1% | column | 4.3k | 5.8k | 1.35× |
    | timeseries | average and alarms of a quarter | column | 273.7 | 359.8 | 1.31× |
    | main | time window, no index | row | 12.5 | 16.5 | 1.31× |
    | main | filtered aggregate | row | 7.98M | 10.24M | 1.28× |
    | timeseries | ingest, 1,000 events a commit | row | 175.4k | 223.7k | 1.28× |
    | main | insert, a commit each | row | 1.4k | 1.8k | 1.26× |
    | timeseries | ingest, 1,000 events a commit | column | 139.0k | 172.2k | 1.24× |
    | timeseries | ingest, a batch of 1,000 a commit (MapSQL's batch call) | row | 544.2k | 665.7k | 1.22× |
    | timeseries | ingest, a batch of 1,000 a commit (MapSQL's batch call) | column | 381.6k | 454.3k | 1.19× |
    | wide | revenue of shipped orders | hybrid | 13.46M | 15.86M | 1.18× |
    | timeseries | average of the last 1% | row | 1.7k | 2.0k | 1.15× |
    | timeseries | a quarter's events, peak and energy | row | 2.5k | 2.9k | 1.14× |
    | timeseries | average and alarms of a quarter | row | 91.9 | 103.2 | 1.12× |
    | timeseries | retention: delete the oldest tenth | column | 5.25M | 5.80M | 1.10× |
    | wide | update an order's status | row | 25.9k | 27.5k | 1.06× |
    | main | lookup, no index (scan) | column | 194.3 | 199.4 | 1.03× |

## Against every rival

MapSQL's best layout as a multiple of each rival's rate (above 1×, in bold: MapSQL faster), at
1,000,000 rows (wide: 100,000). SQLite runs on one core; "SQLite" is the better of its two
schemas (a declared key, or an `INTEGER PRIMARY KEY`).

| Suite | Workload | vs SQLite | vs PostgreSQL, 1 core | vs PostgreSQL, 16 | vs DuckDB, 1 core | vs DuckDB, 16 |
|---|---|---:|---:|---:|---:|---:|
| main | bulk load (one transaction) | 0.19× | **3.87×** | **3.79×** | **23.56×** | **36.53×** |
| main | bulk load, batches of 1,000 (MapSQL's batch call) | 0.35× | **2.96×** | **3.22×** | **1.20×** | **1.34×** |
| main | insert, a commit each | **2.63×** | **1.05×** | **1.14×** | **4.19×** | **3.64×** |
| main | insert, one commit for all | **1.08×** | **5.67×** | **4.45×** | **12.87×** | **24.86×** |
| main | lookup by primary key | 0.94× | **5.87×** | **6.05×** | **91.11×** | **101.54×** |
| main | lookup, no index (scan) | **7.73×** | **8.50×** | **3.27×** | 0.31× | 0.17× |
| main | lookup, with an index | **1.02×** | **46.91×** | **47.75×** | **265.67×** | **310.63×** |
| main | range of 100 keys | 0.61× | **3.20×** | **3.20×** | **49.09×** | **58.83×** |
| main | update by key | 0.82× | **1.78×** | **3.88×** | **28.74×** | **32.19×** |
| main | aggregate by group | **45.61×** | **17.03×** | **5.64×** | **1.04×** | 0.49× |
| main | filtered aggregate | **13.73×** | **15.49×** | **5.33×** | **1.42×** | 0.55× |
| main | time window, no index | **26.45×** | **40.11×** | **13.64×** | 0.34× | 0.38× |
| main | time window, zone map or index | 0.95× | **1.79×** | **1.89×** | **7.09×** | **9.64×** |
| main | delete a tenth | 0.95× | 0.21× | 0.26× | 0.54× | 0.54× |
| wide | bulk load (one transaction) | 0.39× | **1.85×** | **1.89×** | **24.26×** | **33.67×** |
| wide | fetch an order's hot columns | **1.03×** | **7.28×** | **7.51×** | **184.46×** | **198.37×** |
| wide | update an order's status | **1.40×** | **1.13×** | 0.95× | **25.42×** | **27.09×** |
| wide | fetch a whole order | 0.35× | **2.71×** | **2.83×** | **279.72×** | **284.07×** |
| wide | revenue by region | **53.87×** | **27.15×** | **27.09×** | **1.15×** | **1.45×** |
| wide | revenue of shipped orders | **28.87×** | **16.51×** | **16.50×** | **1.02×** | **1.02×** |
| timeseries | ingest, 1,000 events a commit | 0.76× | **2.55×** | **2.53×** | **60.79×** | **82.76×** |
| timeseries | ingest, a batch of 1,000 a commit (MapSQL's batch call) | **1.68×** | **2.77×** | **2.68×** | **2.30×** | **2.21×** |
| timeseries | average of the last 1% | **2.85×** | **4.43×** | **4.53×** | **3.63×** | **3.84×** |
| timeseries | average and alarms of a quarter | **4.67×** | **6.40×** | **6.39×** | 0.46× | 0.33× |
| timeseries | a quarter's events, peak and energy | **74.67×** | **101.04×** | **101.64×** | **7.14×** | **4.71×** |
| timeseries | a quarter's report by sensor | **12.17×** | **5.12×** | **5.12×** | 0.46× | 0.44× |
| timeseries | retention: delete the oldest tenth | **4.11×** | **3.96×** | **5.63×** | **2.73×** | **2.59×** |

### Main suite, 1,000,000 rows

The best MapSQL layout is in bold.

| Workload | MapSQL row | MapSQL column | MapSQL pax | SQLite 3.55.0 | SQLite 3.55.0, INTEGER key | DuckDB 2.0.1, 1 core | DuckDB 2.0.1, 16 cores | PostgreSQL 18.7, 1 core | PostgreSQL 18.7, 16 cores |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| bulk load (one transaction) (rows/s) | **309.6k** | 168.3k | 264.1k | 1.22M | 1.63M | 13.1k | 8.5k | 80.1k | 81.8k |
| bulk load, batches of 1,000 (MapSQL's batch call) (rows/s) | **600.8k** | 339.3k | 446.6k | 1.22M | 1.69M | 499.8k | 449.6k | 202.8k | 186.5k |
| insert, a commit each (commits/s) | 1.8k | 1.8k | **1.8k** | 661.8 | 694.3 | 436.8 | 502.9 | 1.7k | 1.6k |
| insert, one commit for all (rows/s) | **192.3k** | 116.2k | 158.7k | 151.9k | 177.5k | 14.9k | 7.7k | 33.9k | 43.2k |
| lookup by primary key (queries/s) | 232.1k | **412.6k** | 216.0k | 305.9k | 440.4k | 4.5k | 4.1k | 70.3k | 68.2k |
| lookup, no index (scan) (queries/s) | 20.2 | **199.4** | 28.3 | 25.5 | 25.8 | 640.9 | 1.2k | 23.5 | 61.0 |
| lookup, with an index (queries/s) | 914.5k | **916.2k** | 888.5k | 897.4k | 871.5k | 3.4k | 2.9k | 19.5k | 19.2k |
| range of 100 keys (queries/s) | 80.7k | **94.4k** | 76.9k | 105.8k | 155.5k | 1.9k | 1.6k | 29.5k | 29.5k |
| update by key (rows/s) | **82.0k** | 32.0k | 70.7k | 99.5k | 84.4k | 2.9k | 2.5k | 46.0k | 21.1k |
| aggregate by group (rows scanned/s) | 10.90M | **131.49M** | 19.87M | 2.88M | 2.88M | 126.80M | 268.40M | 7.72M | 23.32M |
| filtered aggregate (rows scanned/s) | 10.24M | **239.69M** | 17.33M | 17.22M | 17.46M | 169.02M | 436.62M | 15.47M | 44.96M |
| time window, no index (queries/s) | 16.5 | **699.0** | 25.7 | 25.8 | 26.4 | 2.1k | 1.8k | 17.4 | 51.2 |
| time window, zone map or index (queries/s) | 4.8k | **14.5k** | 7.8k | 15.0k | 15.2k | 2.0k | 1.5k | 8.1k | 7.7k |
| delete a tenth (rows/s) | 171.3k | 153.4k | **213.2k** | 201.3k | 224.3k | 396.1k | 393.9k | 1.02M | 827.9k |

### Main suite, 100,000 rows

| Workload | MapSQL row | MapSQL column | MapSQL pax | SQLite 3.55.0 | SQLite 3.55.0, INTEGER key | DuckDB 2.0.1, 1 core | DuckDB 2.0.1, 16 cores | PostgreSQL 18.7, 1 core | PostgreSQL 18.7, 16 cores |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| bulk load (one transaction) (rows/s) | **297.2k** | 170.2k | 264.1k | 825.8k | 941.5k | 12.7k | 7.2k | 57.6k | 75.3k |
| bulk load, batches of 1,000 (MapSQL's batch call) (rows/s) | **465.3k** | 300.3k | 460.4k | 1.20M | 1.52M | 385.5k | 357.9k | 185.5k | 204.8k |
| insert, a commit each (commits/s) | 1.4k | **1.8k** | 1.5k | 651.8 | 684.0 | 477.2 | 523.7 | 1.7k | 1.6k |
| insert, one commit for all (rows/s) | **169.4k** | 113.2k | 130.9k | 169.3k | 169.5k | 4.8k | 4.4k | 102.0k | 31.4k |
| lookup by primary key (queries/s) | 508.4k | **625.1k** | 600.4k | 388.5k | 536.2k | 4.2k | 3.7k | 84.0k | 95.8k |
| lookup, no index (scan) (queries/s) | 361.7 | **2.0k** | 1.5k | 331.2 | 337.4 | 2.4k | 2.1k | 294.7 | 305.1 |
| lookup, with an index (queries/s) | 907.6k | **926.0k** | 843.0k | 939.0k | 934.5k | 3.4k | 3.0k | 63.2k | 68.2k |
| range of 100 keys (queries/s) | 116.8k | 116.2k | **119.7k** | 127.1k | 187.3k | 1.8k | 1.5k | 46.8k | 46.9k |
| update by key (rows/s) | 166.1k | **168.7k** | 162.0k | 157.7k | 179.6k | 2.3k | 2.2k | 65.6k | 53.9k |
| aggregate by group (rows scanned/s) | 14.74M | **102.78M** | 38.58M | 3.32M | 3.37M | 64.84M | 23.01M | 8.22M | 8.02M |
| filtered aggregate (rows scanned/s) | 13.77M | **102.01M** | 33.15M | 18.80M | 19.11M | 96.00M | 29.51M | 16.95M | 16.79M |
| time window, no index (queries/s) | 250.9 | **3.1k** | 941.2 | 299.0 | 308.7 | 2.1k | 1.5k | 196.3 | 198.4 |
| time window, zone map or index (queries/s) | 7.4k | **25.6k** | 20.8k | 16.7k | 16.8k | 1.7k | 1.7k | 10.3k | 10.2k |
| delete a tenth (rows/s) | 113.6k | 191.2k | **249.4k** | 117.1k | 125.0k | 254.4k | 351.0k | 862.8k | 952.6k |

### Wide suite, 100,000 rows

| Workload | MapSQL row | MapSQL column | MapSQL hybrid | SQLite 3.55.0 | SQLite 3.55.0, INTEGER key | DuckDB 2.0.1, 1 core | DuckDB 2.0.1, 16 cores | PostgreSQL 18.7, 1 core | PostgreSQL 18.7, 16 cores |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| bulk load (one transaction) (rows/s) | **76.4k** | 30.1k | 69.4k | 175.9k | 196.2k | 3.1k | 2.3k | 41.4k | 40.3k |
| fetch an order's hot columns (queries/s) | 348.2k | 316.0k | **555.3k** | 401.3k | 538.2k | 3.0k | 2.8k | 76.3k | 74.0k |
| update an order's status (rows/s) | 27.5k | 9.8k | **53.0k** | 34.3k | 37.8k | 2.1k | 2.0k | 46.8k | 55.8k |
| fetch a whole order (queries/s) | **144.9k** | 23.4k | 131.7k | 317.1k | 412.3k | 518.2 | 510.2 | 53.5k | 51.2k |
| revenue by region (rows scanned/s) | 3.13M | **119.81M** | 18.21M | 2.22M | 2.22M | 104.01M | 82.44M | 4.41M | 4.42M |
| revenue of shipped orders (rows scanned/s) | 2.95M | **107.64M** | 15.86M | 3.73M | 3.69M | 105.45M | 105.67M | 6.52M | 6.52M |

### Time-series suite, 1,000,000 rows

| Workload | MapSQL row | MapSQL column | SQLite 3.55.0 | DuckDB 2.0.1, 1 core | DuckDB 2.0.1, 16 cores | PostgreSQL 18.7, 1 core | PostgreSQL 18.7, 16 cores |
|---|---:|---:|---:|---:|---:|---:|---:|
| ingest, 1,000 events a commit (rows/s) | **223.7k** | 172.2k | 296.2k | 3.7k | 2.7k | 87.7k | 88.4k |
| ingest, a batch of 1,000 a commit (MapSQL's batch call) (rows/s) | **665.7k** | 454.3k | 396.5k | 289.5k | 301.2k | 240.2k | 248.6k |
| average of the last 1% (queries/s) | 2.0k | **5.8k** | 2.0k | 1.6k | 1.5k | 1.3k | 1.3k |
| average and alarms of a quarter (queries/s) | 103.2 | **359.8** | 77.1 | 777.7 | 1.1k | 56.3 | 56.3 |
| a quarter's events, peak and energy (queries/s) | 2.9k | **4.5k** | 60.4 | 631.8 | 957.8 | 44.7 | 44.4 |
| a quarter's report by sensor (queries/s) | 70.6 | **194.6** | 16.0 | 419.1 | 438.1 | 38.0 | 38.0 |
| retention: delete the oldest tenth (rows/s) | 4.30M | **5.80M** | 1.41M | 2.13M | 2.24M | 1.46M | 1.03M |

## A social network

`tools/perf/realdata/social.py` builds a social network from Super User's dump: users, posts,
comments, follows drawn from who answers whom, likes, tags and notifications, with the indexes an
application would make. **social** has 1.57M users, 1.2M posts, 1.8M comments, 11.6M follows,
3.5M likes and 4.7M notifications; **social3** (`--copies 3`) three times that: 4.7M users, 3.6M
posts, 5.4M comments, 34.7M follows, 10.6M likes and 14.2M notifications.
Reads run with parameters sampled from the data; each write runs once and is undone, so every
engine sees the same rows. Times are per execution, the best of three runs.

### social3 (three times the size)

**1 core** (time per execution, best of the runs)

| Query | MapSQL row | MapSQL column | SQLite | PostgreSQL | DuckDB | MapSQL vs fastest rival | Answers |
|---|---:|---:|---:|---:|---:|---:|---|
| a user's profile | 2.8 µs | 5.7 µs | 2.3 µs | 15 µs | 329 µs | 1.21x slower | same |
| a user's home feed | 406 µs | 861 µs | 3.9 ms | 2.8 ms | 127.5 ms | **6.90x faster** | same |
| a user's timeline | 4.3 µs | 8.0 µs | 4.8 µs | 14 µs | 4.8 ms | **1.11x faster** | same |
| a post's thread | 11 µs | 15 µs | 8.5 µs | 20 µs | 3.3 ms | 1.24x slower | same |
| a post's likes, and the viewer's | 3.4 µs | 3.4 µs | 3.0 µs | 15 µs | 1.5 ms | 1.15x slower | same |
| who liked a post, latest 20 | 15 µs | 21 µs | 13 µs | 25 µs | 17.8 ms | 1.15x slower | same |
| a user's latest followers | 100 µs | 159 µs | 86 µs | 158 µs | 91.4 ms | 1.17x slower | same |
| unread notifications | 46 µs | 197 µs | 45 µs | 54 µs | 1.9 ms | 1.01x slower | same |
| a tag's latest posts | 110 µs | 203 µs | 46 µs | 66 µs | 169.2 ms | 2.40x slower | same |
| who to follow (friends of friends) | 119 µs | 121 µs | 126 µs | 417 µs | 11.6 ms | **1.05x faster** | same |
| trending tags this week | 50 µs | 672 µs | 5.0 ms | 337 µs | 3.2 ms | **6.74x faster** | same |
| trending tags this month | 2.5 ms | 5.4 ms | 5.2 ms | 3.3 ms | 6.7 ms | **1.31x faster** | same |
| most followed users | 335.6 ms | 101.8 ms | 163.2 ms | 394.0 ms | 11.3 ms | 9.04x slower | same |
| a new post | 1.1 ms | 1.4 ms | 1.7 ms | 903 µs | 3.2 ms | 1.19x slower | (a write) |
| a like | 1.3 ms | 1.6 ms | 1.7 ms | 1.2 ms | 4.0 ms | 1.09x slower | (a write) |
| a follow | 1.4 ms | 1.8 ms | 1.8 ms | 1.3 ms | 5.6 ms | 1.09x slower | (a write) |
| a comment and its notification | 1.5 ms | 2.0 ms | 1.9 ms | 1.3 ms | 5.1 ms | 1.12x slower | (a write) |
| mark notifications read | 2.0 ms | 2.5 ms | 3.9 ms | 1.4 ms | 3.0 ms | 1.44x slower | (a write) |

MapSQL fastest on 5 of 18 queries at 1 core.

**16 cores** (time per execution, best of the runs)

| Query | MapSQL row | MapSQL column | PostgreSQL | DuckDB | MapSQL vs fastest rival | Answers |
|---|---:|---:|---:|---:|---:|---|
| a user's profile | 2.5 µs | 4.2 µs | 12 µs | 346 µs | **4.69x faster** | same |
| a user's home feed | 405 µs | 922 µs | 2.8 ms | 23.5 ms | **6.86x faster** | same |
| a user's timeline | 4.3 µs | 7.7 µs | 15 µs | 4.3 ms | **3.43x faster** | same |
| a post's thread | 11 µs | 15 µs | 20 µs | 2.2 ms | **1.91x faster** | same |
| a post's likes, and the viewer's | 3.3 µs | 3.5 µs | 15 µs | 1.8 ms | **4.48x faster** | same |
| who liked a post, latest 20 | 15 µs | 22 µs | 25 µs | 4.4 ms | **1.67x faster** | same |
| a user's latest followers | 103 µs | 160 µs | 159 µs | 12.6 ms | **1.55x faster** | same |
| unread notifications | 43 µs | 196 µs | 54 µs | 2.2 ms | **1.26x faster** | same |
| a tag's latest posts | 109 µs | 191 µs | 67 µs | 25.3 ms | 1.64x slower | same |
| who to follow (friends of friends) | 116 µs | 128 µs | 432 µs | 4.4 ms | **3.72x faster** | same |
| trending tags this week | 53 µs | 147 µs | 543 µs | 4.5 ms | **10.25x faster** | same |
| trending tags this month | 1.8 ms | 5.5 ms | 3.2 ms | 4.2 ms | **1.80x faster** | same |
| most followed users | 335.6 ms | 18.9 ms | 113.2 ms | 7.6 ms | 2.49x slower | same |
| a new post | 1.1 ms | 1.1 ms | 736 µs | 3.0 ms | 1.48x slower | (a write) |
| a like | 1.3 ms | 1.4 ms | 726 µs | 3.7 ms | 1.76x slower | (a write) |
| a follow | 1.2 ms | 1.2 ms | 883 µs | 4.5 ms | 1.33x slower | (a write) |
| a comment and its notification | 1.2 ms | 1.5 ms | 898 µs | 4.4 ms | 1.39x slower | (a write) |
| mark notifications read | 2.3 ms | 2.0 ms | 949 µs | 3.6 ms | 2.15x slower | (a write) |

MapSQL fastest on 11 of 18 queries at 16 cores.

Loading social3 (seconds):

| Engine | Load (s) | of which indexes (s) |
|---|---:|---:|
| MapSQL row | 257 | 77 |
| MapSQL column | 287 | 76 |
| SQLite | 165 | 64 |
| PostgreSQL | 147 | 64 |
| DuckDB | 178 | 18 |

### social

**1 core** (time per execution, best of the runs)

| Query | MapSQL row | MapSQL column | SQLite | PostgreSQL | DuckDB | MapSQL vs fastest rival | Answers |
|---|---:|---:|---:|---:|---:|---:|---|
| a user's profile | 2.3 µs | 4.8 µs | 2.4 µs | 12 µs | 336 µs | **1.04x faster** | same |
| a user's home feed | 414 µs | 899 µs | 4.3 ms | 2.7 ms | 53.7 ms | **6.48x faster** | same |
| a user's timeline | 4.0 µs | 7.2 µs | 4.6 µs | 14 µs | 4.7 ms | **1.16x faster** | same |
| a post's thread | 9.1 µs | 13 µs | 7.2 µs | 20 µs | 3.2 ms | 1.25x slower | same |
| a post's likes, and the viewer's | 3.1 µs | 3.1 µs | 2.6 µs | 15 µs | 1.5 ms | 1.16x slower | same |
| who liked a post, latest 20 | 12 µs | 17 µs | 11 µs | 23 µs | 6.5 ms | 1.11x slower | same |
| a user's latest followers | 85 µs | 135 µs | 85 µs | 159 µs | 40.6 ms | 1.01x slower | same |
| unread notifications | 37 µs | 157 µs | 42 µs | 52 µs | 1.5 ms | **1.12x faster** | same |
| a tag's latest posts | 35 µs | 60 µs | 36 µs | 52 µs | 28.9 ms | **1.02x faster** | same |
| who to follow (friends of friends) | 112 µs | 114 µs | 122 µs | 282 µs | 3.5 ms | **1.09x faster** | same |
| trending tags this week | 27 µs | 47 µs | 4.0 ms | 430 µs | 867 µs | **15.93x faster** | same |
| trending tags this month | 1.8 ms | 3.8 ms | 4.2 ms | 1.2 ms | 4.2 ms | 1.49x slower | same |
| most followed users | 112.8 ms | 35.1 ms | 53.6 ms | 141.4 ms | 7.1 ms | 4.93x slower | same |
| a new post | 1.1 ms | 1.3 ms | 1.8 ms | 829 µs | 3.1 ms | 1.32x slower | (a write) |
| a like | 1.2 ms | 1.2 ms | 1.8 ms | 1.0 ms | 3.7 ms | 1.14x slower | (a write) |
| a follow | 1.1 ms | 1.3 ms | 1.7 ms | 1.1 ms | 4.7 ms | 1.00x slower | (a write) |
| a comment and its notification | 1.2 ms | 1.3 ms | 1.8 ms | 1.2 ms | 4.0 ms | 1.01x slower | (a write) |
| mark notifications read | 1.5 ms | 1.8 ms | 2.0 ms | 873 µs | 2.8 ms | 1.72x slower | (a write) |

MapSQL fastest on 7 of 18 queries at 1 core.

**16 cores** (time per execution, best of the runs)

| Query | MapSQL row | MapSQL column | PostgreSQL | DuckDB | MapSQL vs fastest rival | Answers |
|---|---:|---:|---:|---:|---:|---|
| a user's profile | 2.2 µs | 3.7 µs | 11 µs | 348 µs | **5.08x faster** | same |
| a user's home feed | 412 µs | 852 µs | 2.7 ms | 17.0 ms | **6.49x faster** | same |
| a user's timeline | 5.5 µs | 6.6 µs | 14 µs | 4.2 ms | **2.56x faster** | same |
| a post's thread | 9.2 µs | 13 µs | 20 µs | 2.2 ms | **2.16x faster** | same |
| a post's likes, and the viewer's | 3.0 µs | 3.0 µs | 14 µs | 1.7 ms | **4.89x faster** | same |
| who liked a post, latest 20 | 12 µs | 17 µs | 23 µs | 3.2 ms | **1.95x faster** | same |
| a user's latest followers | 85 µs | 134 µs | 167 µs | 10.0 ms | **1.96x faster** | same |
| unread notifications | 36 µs | 155 µs | 53 µs | 2.0 ms | **1.47x faster** | same |
| a tag's latest posts | 35 µs | 58 µs | 54 µs | 11.4 ms | **1.55x faster** | same |
| who to follow (friends of friends) | 111 µs | 116 µs | 294 µs | 2.7 ms | **2.63x faster** | same |
| trending tags this week | 28 µs | 47 µs | 245 µs | 859 µs | **8.75x faster** | same |
| trending tags this month | 615 µs | 1.8 ms | 1.8 ms | 2.5 ms | **2.96x faster** | same |
| most followed users | 112.9 ms | 20.7 ms | 50.5 ms | 14.9 ms | 1.39x slower | same |
| a new post | 1.1 ms | 998 µs | 725 µs | 3.0 ms | 1.38x slower | (a write) |
| a like | 1.1 ms | 1.1 ms | 735 µs | 3.0 ms | 1.50x slower | (a write) |
| a follow | 921 µs | 1.1 ms | 773 µs | 3.9 ms | 1.19x slower | (a write) |
| a comment and its notification | 1.1 ms | 1.1 ms | 851 µs | 3.3 ms | 1.24x slower | (a write) |
| mark notifications read | 1.4 ms | 1.7 ms | 807 µs | 3.1 ms | 1.78x slower | (a write) |

MapSQL fastest on 12 of 18 queries at 16 cores.

## Super User

Super User's public dump (Stack Exchange, CC BY-SA): 1.57M users, 1.25M posts, 1.9M comments,
5.4M votes, 2.3M badges and 3.6M history entries. Lookups, a user's posts, a question's answers, votes by type, top tags, and an update.
A warming pass ran first; times are the best of three.

**1 core** (time per execution, best of the runs)

| Query | MapSQL row | MapSQL column | SQLite | PostgreSQL | DuckDB | MapSQL vs fastest rival | Answers |
|---|---:|---:|---:|---:|---:|---:|---|
| a user by id | 2.4 µs | 3.8 µs | 2.3 µs | 12 µs | 327 µs | 1.05x slower | same |
| a user's top posts | 4.2 µs | 5.9 µs | 4.5 µs | 23 µs | 4.1 ms | **1.07x faster** | same |
| a question's answers | 3.3 µs | 4.4 µs | 2.8 µs | 13 µs | 546 µs | 1.16x slower | same |
| a post's comments | 3.6 µs | 4.5 µs | 2.9 µs | 13 µs | 565 µs | 1.24x slower | same |
| a user's badges | 3.5 µs | 3.9 µs | 3.5 µs | 13 µs | 525 µs | **1.01x faster** | same |
| a post's votes by type | 2.8 µs | 2.6 µs | 2.7 µs | 14 µs | 504 µs | **1.06x faster** | same |
| top tags | 387 µs | 208 µs | 254 µs | 911 µs | 559 µs | **1.22x faster** | same |
| top users by reputation | 142.5 ms | 35.0 ms | 74.9 ms | 142.4 ms | 5.7 ms | 6.12x slower | same |
| questions per year | 178.7 ms | 33.5 ms | 164.4 ms | 211.1 ms | 49.7 ms | **1.48x faster** | same |
| unanswered questions | 157.8 ms | 20.4 ms | 103.1 ms | 188.2 ms | 3.6 ms | 5.61x slower | same |
| votes by type | 154.9 ms | 41.1 ms | 918.5 ms | 330.1 ms | 27.7 ms | 1.48x slower | same |
| most common badges | 104.1 ms | 36.2 ms | 302.1 ms | 176.2 ms | 6.0 ms | 6.07x slower | same |
| top answerers | 450.6 ms | 215.5 ms | 873.5 ms | 777.1 ms | 123.8 ms | 1.74x slower | same |
| self-answered accepted questions | 335.7 ms | 76.8 ms | 228.2 ms | 484.0 ms | 53.9 ms | 1.42x slower | same |
| comments per user, top 20 | 152.2 ms | 44.5 ms | 621.7 ms | 314.7 ms | 26.3 ms | 1.69x slower | same |
| bump a user's views | 601 µs | 639 µs | 1.5 ms | 586 µs | 2.6 ms | 1.03x slower | differ: different row counts |

MapSQL fastest on 5 of 16 queries at 1 core.

**16 cores** (time per execution, best of the runs)

| Query | MapSQL row | MapSQL column | PostgreSQL | DuckDB | MapSQL vs fastest rival | Answers |
|---|---:|---:|---:|---:|---:|---|
| a user by id | 2.2 µs | 3.6 µs | 11 µs | 338 µs | **4.98x faster** | same |
| a user's top posts | 4.1 µs | 5.7 µs | 24 µs | 2.6 ms | **5.99x faster** | same |
| a question's answers | 3.3 µs | 4.4 µs | 12 µs | 591 µs | **3.66x faster** | same |
| a post's comments | 3.7 µs | 4.6 µs | 13 µs | 596 µs | **3.47x faster** | same |
| a user's badges | 3.4 µs | 4.0 µs | 13 µs | 671 µs | **3.71x faster** | same |
| a post's votes by type | 2.9 µs | 2.6 µs | 13 µs | 577 µs | **4.87x faster** | same |
| top tags | 387 µs | 207 µs | 733 µs | 659 µs | **3.18x faster** | same |
| top users by reputation | 140.7 ms | 13.2 ms | 41.3 ms | 5.2 ms | 2.54x slower | same |
| questions per year | 168.2 ms | 14.6 ms | 111.7 ms | 11.2 ms | 1.31x slower | same |
| unanswered questions | 145.1 ms | 20.5 ms | 77.4 ms | 1.3 ms | 15.87x slower | same |
| votes by type | 156.9 ms | 14.9 ms | 83.1 ms | 3.7 ms | 4.03x slower | same |
| most common badges | 103.5 ms | 16.0 ms | 42.8 ms | 2.4 ms | 6.61x slower | same |
| top answerers | 450.5 ms | 111.1 ms | 769.2 ms | 52.7 ms | 2.11x slower | same |
| self-answered accepted questions | 364.2 ms | 26.6 ms | 178.2 ms | 20.1 ms | 1.32x slower | same |
| comments per user, top 20 | 145.7 ms | 26.6 ms | 140.9 ms | 6.4 ms | 4.19x slower | same |
| bump a user's views | 652 µs | 658 µs | 589 µs | 2.5 ms | 1.11x slower | differ: different row counts |

MapSQL fastest on 7 of 16 queries at 16 cores.

DuckDB reports 2,000 changed rows for "bump a user's views" where the other drivers report 0:
how its C API counts an `UPDATE`, not a different answer.

## TPC-H

The 22 TPC-H queries, as DuckDB spells them with the specification's validation parameters, with
only the keys indexed. Each engine had 300 s per query; "error" is a query stopped at that limit
(at scale 1: SQLite on Q17, Q20 and Q22; PostgreSQL on Q17 at 16 cores and Q20, which run their
correlated subqueries once per outer row). MapSQL finished every query, every answer the
reference's.

### Scale 1 (2027-01-01, on 3.0.0)

**1 core** (time per execution, best of the runs)

| Query | MapSQL row | MapSQL column | SQLite | PostgreSQL | DuckDB | MapSQL vs fastest rival | Answers |
|---|---:|---:|---:|---:|---:|---:|---|
| Q1 | 1.25 s | 721.9 ms | 3.00 s | 2.82 s | 83.6 ms | 8.64x slower | same |
| Q2 | 74.7 ms | 18.4 ms | 20.4 ms | 130.4 ms | 8.1 ms | 2.26x slower | same |
| Q3 | 608.0 ms | 161.7 ms | 436.5 ms | 385.4 ms | 41.8 ms | 3.87x slower | same |
| Q4 | 562.4 ms | 136.2 ms | 187.4 ms | 160.8 ms | 38.2 ms | 3.57x slower | same |
| Q5 | 639.5 ms | 207.8 ms | 536.8 ms | 210.8 ms | 45.4 ms | 4.58x slower | same |
| Q6 | 453.0 ms | 129.0 ms | 551.2 ms | 356.6 ms | 23.4 ms | 5.52x slower | same |
| Q7 | 616.7 ms | 175.4 ms | 3.50 s | 331.5 ms | 47.1 ms | 3.72x slower | same |
| Q8 | 631.8 ms | 158.4 ms | 709.2 ms | 388.3 ms | 41.6 ms | 3.81x slower | same |
| Q9 | 996.3 ms | 468.3 ms | 1.69 s | 1.24 s | 145.0 ms | 3.23x slower | same |
| Q10 | 679.7 ms | 234.8 ms | 856.0 ms | 560.7 ms | 73.1 ms | 3.21x slower | same |
| Q11 | 126.9 ms | 37.8 ms | 453.8 ms | 102.8 ms | 12.5 ms | 3.03x slower | same |
| Q12 | 765.5 ms | 288.7 ms | 949.5 ms | 671.7 ms | 46.2 ms | 6.25x slower | same |
| Q13 | 518.6 ms | 415.9 ms | 4.50 s | 572.9 ms | 148.5 ms | 2.80x slower | same |
| Q14 | 478.8 ms | 115.3 ms | 587.2 ms | 362.0 ms | 30.9 ms | 3.74x slower | same |
| Q15 | 909.6 ms | 205.1 ms | 532.9 ms | 367.8 ms | 26.8 ms | 7.66x slower | same |
| Q16 | 135.5 ms | 86.0 ms | 98.6 ms | 239.6 ms | 40.4 ms | 2.13x slower | same |
| Q17 | 709.8 ms | 123.8 ms | error | 867.20 s | 41.6 ms | 2.97x slower | same |
| Q18 | 1.17 s | 539.1 ms | 475.9 ms | 944.1 ms | 162.4 ms | 3.32x slower | same |
| Q19 | 845.3 ms | 326.8 ms | 710.1 ms | 550.2 ms | 31.6 ms | 10.35x slower | same |
| Q20 | 1.01 s | 564.0 ms | error | error | 48.8 ms | 11.55x slower | same |
| Q21 | 1.46 s | 422.2 ms | 1.67 s | 663.7 ms | 104.3 ms | 4.05x slower | same |
| Q22 | 105.7 ms | 39.3 ms | error | 136.5 ms | 34.2 ms | 1.15x slower | same |

MapSQL fastest on 0 of 22 queries at 1 core.

**16 cores** (time per execution, best of the runs)

| Query | MapSQL row | MapSQL column | PostgreSQL | DuckDB | MapSQL vs fastest rival | Answers |
|---|---:|---:|---:|---:|---:|---|
| Q1 | 1.25 s | 105.4 ms | 496.2 ms | 12.1 ms | 8.74x slower | same |
| Q2 | 73.8 ms | 11.3 ms | 129.5 ms | 9.5 ms | 1.18x slower | same |
| Q3 | 607.4 ms | 42.7 ms | 130.5 ms | 31.1 ms | 1.37x slower | same |
| Q4 | 566.1 ms | 42.7 ms | 58.4 ms | 16.3 ms | 2.62x slower | same |
| Q5 | 642.1 ms | 38.5 ms | 71.4 ms | 22.9 ms | 1.68x slower | same |
| Q6 | 464.3 ms | 40.1 ms | 87.3 ms | 4.1 ms | 9.70x slower | same |
| Q7 | 616.8 ms | 53.8 ms | 97.6 ms | 21.6 ms | 2.49x slower | same |
| Q8 | 628.4 ms | 52.4 ms | 91.8 ms | 16.3 ms | 3.21x slower | same |
| Q9 | 994.7 ms | 125.1 ms | 286.6 ms | 56.9 ms | 2.20x slower | same |
| Q10 | 680.9 ms | 97.4 ms | 179.7 ms | 27.8 ms | 3.50x slower | same |
| Q11 | 125.9 ms | 18.8 ms | 42.4 ms | 5.9 ms | 3.21x slower | same |
| Q12 | 769.6 ms | 74.6 ms | 133.9 ms | 18.4 ms | 4.06x slower | same |
| Q13 | 512.9 ms | 112.5 ms | 259.4 ms | 43.8 ms | 2.57x slower | same |
| Q14 | 478.5 ms | 38.9 ms | 96.5 ms | 12.8 ms | 3.03x slower | same |
| Q15 | 911.9 ms | 39.0 ms | 112.4 ms | 6.8 ms | 5.75x slower | same |
| Q16 | 136.3 ms | 80.4 ms | 88.2 ms | 37.1 ms | 2.17x slower | same |
| Q17 | 708.1 ms | 45.2 ms | error | 13.9 ms | 3.26x slower | same |
| Q18 | 1.18 s | 431.6 ms | 1.23 s | 28.6 ms | 15.09x slower | same |
| Q19 | 847.1 ms | 76.9 ms | 129.2 ms | 14.6 ms | 5.25x slower | same |
| Q20 | 1.01 s | 546.6 ms | error | 25.9 ms | 21.14x slower | same |
| Q21 | 1.47 s | 81.4 ms | 158.7 ms | 37.6 ms | 2.17x slower | same |
| Q22 | 103.1 ms | 21.6 ms | 48.8 ms | 29.8 ms | **1.38x faster** | same |

MapSQL fastest on 1 of 22 queries at 16 cores.

### Scale 10 (2026-12-31, session B, before the last changes)

Scale 10's 60 million lineitems in five engines need more disk than the benchmark machine has
beside the social data, so this is session B's run from earlier the same day, before Part 10's
changes (the server's sync thread, sorted index builds, parallel top-N, the time limit, the
evaluator's fix and the hash seed). SQLite didn't finish about a third of the queries in 300 s
at this scale.

**1 core** (time per execution, best of the runs)

| Query | MapSQL row | MapSQL column | SQLite | PostgreSQL | DuckDB | MapSQL vs fastest rival | Answers |
|---|---:|---:|---:|---:|---:|---:|---|
| Q1 | 20.15 s | 7.21 s | 43.19 s | 25.04 s | 841.7 ms | 8.57x slower | same |
| Q2 | 1.27 s | 278.1 ms | 211.4 ms | 1.82 s | 50.6 ms | 5.49x slower | same |
| Q3 | 19.23 s | 1.70 s | 25.62 s | 9.83 s | 473.5 ms | 3.60x slower | same |
| Q4 | 18.59 s | 1.44 s | 22.08 s | 7.03 s | 384.3 ms | 3.75x slower | same |
| Q5 | 19.64 s | 2.36 s | 57.85 s | 8.42 s | 453.9 ms | 5.19x slower | same |
| Q6 | 14.89 s | 1.09 s | 14.07 s | 3.26 s | 229.5 ms | 4.74x slower | same |
| Q7 | 19.18 s | 1.77 s | timed out | 5.64 s | 476.9 ms | 3.71x slower | same |
| Q8 | 18.19 s | 1.69 s | timed out | 5.54 s | 407.1 ms | 4.15x slower | same |
| Q9 | 24.97 s | 6.89 s | 46.83 s | timed out | 1.94 s | 3.56x slower | same |
| Q10 | 18.17 s | 2.52 s | 27.38 s | 6.82 s | 816.2 ms | 3.09x slower | same |
| Q11 | 1.27 s | 381.2 ms | 5.49 s | 1.30 s | 66.9 ms | 5.70x slower | same |
| Q12 | 18.62 s | 2.96 s | 27.07 s | 5.96 s | 466.2 ms | 6.35x slower | same |
| Q13 | 6.69 s | 5.60 s | 62.09 s | 7.56 s | 1.76 s | 3.19x slower | same |
| Q14 | 15.30 s | 1.22 s | 18.67 s | 3.09 s | 380.8 ms | 3.19x slower | same |
| Q15 | 29.03 s | 2.14 s | 18.67 s | 3.80 s | 270.8 ms | 7.91x slower | same |
| Q16 | 1.65 s | 1.16 s | 1.15 s | 2.57 s | 262.2 ms | 4.43x slower | same |
| Q17 | 28.61 s | 1.26 s | timed out | timed out | 411.4 ms | 3.06x slower | same |
| Q18 | 34.89 s | 6.01 s | 13.54 s | 34.26 s | 2.19 s | 2.74x slower | same |
| Q19 | 16.97 s | 4.59 s | 17.43 s | 4.97 s | 290.9 ms | 15.78x slower | same |
| Q20 | 21.95 s | 7.60 s | timed out | timed out | 525.4 ms | 14.46x slower | same |
| Q21 | 47.65 s | 4.94 s | 34.16 s | 17.30 s | 1.18 s | 4.19x slower | same |
| Q22 | 1.10 s | 458.0 ms | timed out | 3.89 s | 329.5 ms | 1.39x slower | same |

MapSQL fastest on 0 of 22 queries at 1 core.

**16 cores** (time per execution, best of the runs)

| Query | MapSQL row | MapSQL column | PostgreSQL | DuckDB | MapSQL vs fastest rival | Answers |
|---|---:|---:|---:|---:|---:|---|
| Q1 | 21.11 s | 943.3 ms | 3.66 s | 98.6 ms | 9.57x slower | same |
| Q2 | 1.24 s | 124.6 ms | 1.65 s | 23.6 ms | 5.27x slower | same |
| Q3 | 19.21 s | 308.1 ms | 1.93 s | 94.4 ms | 3.26x slower | same |
| Q4 | 18.62 s | 265.0 ms | 4.32 s | 77.2 ms | 3.43x slower | same |
| Q5 | 19.53 s | 405.3 ms | 1.57 s | 91.4 ms | 4.44x slower | same |
| Q6 | 15.00 s | 156.3 ms | 770.8 ms | 29.9 ms | 5.23x slower | same |
| Q7 | 19.10 s | 302.1 ms | 1.44 s | 88.4 ms | 3.42x slower | same |
| Q8 | 19.32 s | 322.7 ms | 3.26 s | 101.3 ms | 3.19x slower | same |
| Q9 | 24.59 s | 5.68 s | - | 246.4 ms | 23.06x slower | same |
| Q10 | 19.45 s | 939.5 ms | 2.14 s | 173.6 ms | 5.41x slower | same |
| Q11 | 1.27 s | 143.2 ms | 394.1 ms | 16.4 ms | 8.71x slower | same |
| Q12 | 18.93 s | 543.7 ms | 1.15 s | 74.5 ms | 7.30x slower | same |
| Q13 | 6.69 s | 1.65 s | 8.61 s | 245.5 ms | 6.71x slower | same |
| Q14 | 15.05 s | 240.7 ms | 945.3 ms | 89.2 ms | 2.70x slower | same |
| Q15 | 28.67 s | 444.0 ms | 1.07 s | 57.3 ms | 7.75x slower | same |
| Q16 | 1.62 s | 1.07 s | 710.5 ms | 85.6 ms | 12.45x slower | same |
| Q17 | 29.12 s | 198.3 ms | - | 60.0 ms | 3.30x slower | same |
| Q18 | 34.91 s | 4.67 s | 16.02 s | 277.5 ms | 16.83x slower | same |
| Q19 | 17.14 s | 6.71 s | 1.19 s | 63.9 ms | 105.07x slower | same |
| Q20 | 21.90 s | 7.06 s | - | 101.7 ms | 69.40x slower | same |
| Q21 | 47.78 s | 894.9 ms | 4.89 s | 178.1 ms | 5.02x slower | same |
| Q22 | 1.16 s | 177.1 ms | 606.6 ms | 70.4 ms | 2.52x slower | same |

MapSQL fastest on 0 of 22 queries at 16 cores.

## Each binding against its language's SQLite

The same Super User queries through each binding and the store that language usually uses:
Python's `sqlite3`, better-sqlite3 for Node, mattn/go-sqlite3, rusqlite, and SQLite's C API from
C++. Each cell is SQLite's time divided by MapSQL's (above 1×, in bold: MapSQL faster).

| Language | a user by id | a post's comments | a user's top posts | votes by type | bump a user's views |
|---|---:|---:|---:|---:|---:|
| python | **1.18×** | **1.17×** | **1.68×** | **4.38×** | 0.98× |
| javascript | 0.89× | **1.94×** | **2.75×** | **3.94×** | 0.98× |
| go | **1.19×** | **1.01×** | **1.47×** | **4.26×** | **1.12×** |
| rust | **1.51×** | **1.29×** | **2.24×** | **3.98×** | **1.25×** |
| cpp | **1.68×** | **1.39×** | **2.29×** | **4.27×** | **1.18×** |
