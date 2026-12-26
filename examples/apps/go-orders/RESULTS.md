## Go orders

Measured on its own (`go run . -seconds 10`, as `examples/apps/run_all.sh` runs it; in the full run, right after the JavaScript app's million writes, it placed 282 a second) on 2026-12-27: Linux x86_64, 16 threads, 13th Gen Intel(R) Core(TM) i5-13450HX; files on a
local NVMe disk. Your numbers will differ; the ratios are what to look at.

```text
orders placed:       4069 (407 a second, each a synced transaction; 0 retries)
reports read:        7826 (783 a second, by 4 readers at the same time)
reports that saw half an order: 0
totals match the lines: true (4069 orders)
```
