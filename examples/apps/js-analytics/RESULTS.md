## JavaScript analytics

Measured with `examples/apps/run_all.sh` on 2026-12-27: Linux x86_64, 16 threads, 13th Gen Intel(R) Core(TM) i5-13450HX; files on a
local NVMe disk. Your numbers will differ; the ratios are what to look at.


### 100,000 page views

| Engine | ingest (events/s) | last hour by page (ms) | by country (ms) | slow pages (ms) |
|---|---:|---:|---:|---:|
| MapSQL row | 226,710 | 5.98 | 7.3 | 4.6 |
| MapSQL column | 57,743 | 3.68 | 4.8 | 1.8 |
| node:sqlite | 583,453 | 15.66 | 24.4 | 7.0 |

The same answers everywhere: yes

### 1,000,000 page views

| Engine | ingest (events/s) | last hour by page (ms) | by country (ms) | slow pages (ms) |
|---|---:|---:|---:|---:|
| MapSQL row | 170,942 | 37.69 | 73.2 | 46.1 |
| MapSQL column | 92,997 | 3.01 | 50.0 | 18.6 |
| node:sqlite | 542,018 | 15.97 | 269.4 | 81.8 |

The same answers everywhere: yes
