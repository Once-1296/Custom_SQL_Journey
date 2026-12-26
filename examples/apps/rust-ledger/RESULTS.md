## Rust ledger

Measured with `examples/apps/run_all.sh` on 2026-12-27: Linux x86_64, 16 threads, 13th Gen Intel(R) Core(TM) i5-13450HX; files on a
local NVMe disk. Your numbers will differ; the ratios are what to look at.

```text
transfers done:    42742 (10329 a second, in batches of 1000)
transfers refused: 7258 (would have overdrawn an account; undone, the batch went on)
money at the start 1000000, at the end 1000000: the same
```
