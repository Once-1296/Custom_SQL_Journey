## Go orders

Measured with `examples/apps/run_all.sh` on 2026-12-27: Linux x86_64, 16 threads, 13th Gen Intel(R) Core(TM) i5-13450HX; files on a
local NVMe disk. Your numbers will differ; the ratios are what to look at.

```text
orders placed:       4252 (425 a second, each a synced transaction; 0 retries)
reports read:        7780 (778 a second, by 4 readers at the same time)
reports that saw half an order: 0
totals match the lines: true (4252 orders)
```
