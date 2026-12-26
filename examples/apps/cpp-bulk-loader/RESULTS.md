## C++ bulk loader

Measured with `examples/apps/run_all.sh` on 2026-12-27: Linux x86_64, 16 threads, 13th Gen Intel(R) Core(TM) i5-13450HX; files on a
local NVMe disk. Your numbers will differ; the ratios are what to look at.

### Loading 1000000 readings

| How | rows/s |
|---|---:|
| a commit per row (each synced; 2000 rows) | 1346 |
| one transaction | 182753 |
| transactions of 1,000 rows | 156290 |

### The daily report on each layout

| Layout | report (ms) | answer |
|---|---:|---:|
| row | 94.4 | 24.7999 |
| column | 19.5 | 24.7999 |
| pax | 61.1 | 24.7999 |
