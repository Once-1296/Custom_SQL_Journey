## JavaScript analytics

Measured with `examples/apps/run_all.sh` on 2026-12-27: Linux x86_64, 16 threads, 13th Gen Intel(R) Core(TM) i5-13450HX; files on a
local NVMe disk. Your numbers will differ; the ratios are what to look at.


### 100,000 page views

| Engine | ingest (events/s) | last hour by page (ms) | by country (ms) | slow pages (ms) |
|---|---:|---:|---:|---:|
| MapSQL row | 152,712 | 5.91 | 8.5 | 4.5 |
| MapSQL column | 50,505 | 3.39 | 5.2 | 1.8 |
| node:sqlite | 546,236 | 15.80 | 24.3 | 7.0 |

The same answers everywhere: yes

### 1,000,000 page views

| Engine | ingest (events/s) | last hour by page (ms) | by country (ms) | slow pages (ms) |
|---|---:|---:|---:|---:|
| MapSQL row | 218,957 | 37.35 | 87.3 | 45.2 |
| MapSQL column | 66,155 | 2.97 | 53.2 | 17.7 |
| node:sqlite | 540,449 | 15.50 | 260.3 | 81.6 |

The same answers everywhere: yes
