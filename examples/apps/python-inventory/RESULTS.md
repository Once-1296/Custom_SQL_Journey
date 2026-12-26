## Python inventory

Measured with `examples/apps/run_all.sh` on 2026-12-27: Linux x86_64, 16 threads, 13th Gen Intel(R) Core(TM) i5-13450HX; files on a
local NVMe disk. Your numbers will differ; the ratios are what to look at.


### 2000 orders

| Engine | orders/s | order totals/s | sales report (ms) |
|---|---:|---:|---:|
| MapSQL row | 801 | 33979 | 0.74 |
| MapSQL column | 816 | 48161 | 0.36 |
| sqlite3 3.55.0 | 1241 | 78737 | 1.55 |

The same answers everywhere: yes

### 20000 orders

| Engine | orders/s | order totals/s | sales report (ms) |
|---|---:|---:|---:|
| MapSQL row | 1307 | 115725 | 3.36 |
| MapSQL column | 1033 | 79216 | 1.79 |
| sqlite3 3.55.0 | 564 | 169901 | 9.23 |

The same answers everywhere: yes
