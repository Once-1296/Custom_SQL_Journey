## JavaScript analytics

Measured with `examples/apps/run_all.sh` on 2026-12-26: Linux x86_64, 16 threads, 13th Gen Intel(R) Core(TM) i5-13450HX; files on a
local NVMe disk. Your numbers will differ; the ratios are what to look at.


### 100,000 page views

| Engine | ingest (events/s) | last hour by page (ms) | by country (ms) | slow pages (ms) |
|---|---:|---:|---:|---:|
| MapSQL row | 52,597 | 9.78 | 10.6 | 7.7 |
| MapSQL column | 45,685 | 8.40 | 9.6 | 7.3 |
| node:sqlite | 742,226 | 15.30 | 24.3 | 6.8 |

The same answers everywhere: yes

### 1,000,000 page views

| Engine | ingest (events/s) | last hour by page (ms) | by country (ms) | slow pages (ms) |
|---|---:|---:|---:|---:|
| MapSQL row | 44,346 | 81.50 | 123.4 | 90.2 |
| MapSQL column | 54,418 | 7.86 | 107.2 | 82.0 |
| node:sqlite | 735,284 | 15.08 | 259.6 | 81.1 |

The same answers everywhere: yes
