## Python inventory

Measured with `examples/apps/run_all.sh` on 2026-12-27: Linux x86_64, 16 threads, 13th Gen Intel(R) Core(TM) i5-13450HX; files on a
local NVMe disk. Your numbers will differ; the ratios are what to look at.


### 2000 orders

| Engine | orders/s | order totals/s | sales report (ms) |
|---|---:|---:|---:|
| MapSQL row | 778 | 28383 | 0.93 |
| MapSQL column | 773 | 49938 | 0.37 |
| sqlite3 3.55.0 | 1199 | 86190 | 1.56 |

The same answers everywhere: yes

### 20000 orders

| Engine | orders/s | order totals/s | sales report (ms) |
|---|---:|---:|---:|
| MapSQL row | 1209 | 105682 | 3.07 |
| MapSQL column | 1230 | 110781 | 1.76 |
| sqlite3 3.55.0 | 789 | 380243 | 9.07 |

The same answers everywhere: yes
