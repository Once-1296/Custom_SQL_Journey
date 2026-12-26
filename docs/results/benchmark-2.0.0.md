
#### 10000 rows

| Workload | MapSQL row | MapSQL column | MapSQL pax | SQLite 3.55.0 |
|---|---:|---:|---:|---:|
| bulk load (one transaction) (rows/s) | 52.2k | 40.0k | 49.6k | 1.18M |
| insert, a commit each (commits/s) | 797.3 | 967.8 | 800.8 | 642.4 |
| insert, one commit for all (rows/s) | 52.3k | 47.6k | 47.6k | 189.0k |
| lookup by primary key (queries/s) | 181.7k | 181.5k | 188.6k | 617.2k |
| lookup, no index (scan) (queries/s) | 2.0k | 2.4k | 2.4k | 4.3k |
| lookup, with an index (queries/s) | 102.9k | 97.0k | 99.0k | 950.6k |
| range of 100 keys (queries/s) | 19.8k | 15.8k | 19.0k | 183.2k |
| update by key (rows/s) | 41.0k | 26.3k | 36.7k | 195.7k |
| aggregate by group (rows scanned/s) | 5.62M | 6.23M | 5.95M | 4.41M |
| filtered aggregate (rows scanned/s) | 5.58M | 6.44M | 6.06M | 23.47M |
| time window, no index (queries/s) | 973.7 | 1.1k | 1.1k | 4.2k |
| time window, zone map or index (queries/s) | 1.4k | 1.6k | 1.6k | 22.3k |
| delete a tenth (rows/s) | 36.5k | 61.1k | 48.6k | 28.0k |

Every engine gave the same answers: yes

#### 100000 rows

| Workload | MapSQL row | MapSQL column | MapSQL pax | SQLite 3.55.0 |
|---|---:|---:|---:|---:|
| bulk load (one transaction) (rows/s) | 56.0k | 36.9k | 51.9k | 1.23M |
| insert, a commit each (commits/s) | 1.5k | 1.4k | 1.5k | 767.0 |
| insert, one commit for all (rows/s) | 60.4k | 41.7k | 44.8k | 174.9k |
| lookup by primary key (queries/s) | 131.4k | 161.0k | 131.6k | 408.2k |
| lookup, no index (scan) (queries/s) | 121.7 | 271.6 | 130.2 | 338.8 |
| lookup, with an index (queries/s) | 65.2k | 86.9k | 63.3k | 734.0k |
| range of 100 keys (queries/s) | 22.5k | 15.5k | 22.0k | 126.3k |
| update by key (rows/s) | 22.9k | 16.6k | 26.5k | 130.9k |
| aggregate by group (rows scanned/s) | 5.54M | 7.77M | 5.62M | 3.37M |
| filtered aggregate (rows scanned/s) | 5.61M | 7.80M | 5.75M | 18.72M |
| time window, no index (queries/s) | 83.6 | 138.3 | 85.2 | 305.1 |
| time window, zone map or index (queries/s) | 1.1k | 1.4k | 1.3k | 16.9k |
| delete a tenth (rows/s) | 79.3k | 71.1k | 76.1k | 168.6k |

Every engine gave the same answers: yes

#### 1000000 rows

| Workload | MapSQL row | MapSQL column | MapSQL pax | SQLite 3.55.0 |
|---|---:|---:|---:|---:|
| bulk load (one transaction) (rows/s) | 54.1k | 37.6k | 49.7k | 982.9k |
| insert, a commit each (commits/s) | 1.5k | 1.3k | 1.7k | 742.7 |
| insert, one commit for all (rows/s) | 44.3k | 51.2k | 43.5k | 203.4k |
| lookup by primary key (queries/s) | 43.1k | 44.5k | 42.7k | 302.7k |
| lookup, no index (scan) (queries/s) | 11.7 | 23.1 | 12.5 | 25.5 |
| lookup, with an index (queries/s) | 27.0k | 33.1k | 26.7k | 801.6k |
| range of 100 keys (queries/s) | 16.7k | 11.9k | 16.2k | 107.9k |
| update by key (rows/s) | 13.7k | 10.0k | 11.5k | 102.7k |
| aggregate by group (rows scanned/s) | 5.79M | 7.24M | 5.84M | 2.86M |
| filtered aggregate (rows scanned/s) | 5.78M | 7.27M | 5.88M | 17.66M |
| time window, no index (queries/s) | 8.5 | 12.4 | 8.6 | 26.1 |
| time window, zone map or index (queries/s) | 1.2k | 1.4k | 1.2k | 15.0k |
| delete a tenth (rows/s) | 60.6k | 57.2k | 55.5k | 152.5k |

Every engine gave the same answers: yes
