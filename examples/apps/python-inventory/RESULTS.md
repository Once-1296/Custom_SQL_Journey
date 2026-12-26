## Python inventory

Measured with `examples/apps/run_all.sh` on 2026-12-26: Linux x86_64, 16 threads, 13th Gen Intel(R) Core(TM) i5-13450HX; files on a
local NVMe disk. Your numbers will differ; the ratios are what to look at.


### 2000 orders

| Engine | orders/s | order totals/s | sales report (ms) |
|---|---:|---:|---:|
| MapSQL row | 883 | 49138 | 0.91 |
| MapSQL column | 802 | 54625 | 0.88 |
| sqlite3 3.55.0 | 1258 | 98126 | 1.57 |

The same answers everywhere: yes

### 20000 orders

| Engine | orders/s | order totals/s | sales report (ms) |
|---|---:|---:|---:|
| MapSQL row | 1224 | 81650 | 4.77 |
| MapSQL column | 1172 | 80607 | 4.67 |
| sqlite3 3.55.0 | 1911 | 162279 | 8.99 |

The same answers everywhere: yes
