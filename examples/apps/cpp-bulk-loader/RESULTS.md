## C++ bulk loader

Measured with `examples/apps/run_all.sh` on 2026-12-26: Linux x86_64, 16 threads, 13th Gen Intel(R) Core(TM) i5-13450HX; files on a
local NVMe disk. Your numbers will differ; the ratios are what to look at.

### Loading 1000000 readings

| How | rows/s |
|---|---:|
| a commit per row (each synced; 2000 rows) | 1094 |
| one transaction | 53018 |
| transactions of 1,000 rows | 48998 |

### The daily report on each layout

| Layout | report (ms) | answer |
|---|---:|---:|
| row | 113.9 | 24.7999 |
| column | 89.7 | 24.7999 |
| pax | 118.6 | 24.7999 |
