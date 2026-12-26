# Results

What MapSQL 2.0 was measured and tested against, with the commands to repeat each run.

- **[Benchmarks](benchmarks.md)**: the master benchmark, the same workloads on MapSQL (each layout)
  and SQLite through their C APIs, at 10,000, 100,000 and 1,000,000 rows, with equal durability.
- **[Example apps](apps.md)**: five realistic programs in five languages, measuring what layouts,
  zone maps, transactions and concurrency buy, against SQLite where the language has it built in.
- **[Testing campaigns](testing.md)**: 18 million queries compared with SQLite, a crash injected at
  every I/O point, model tests, the privilege matrix, and fuzzing.
