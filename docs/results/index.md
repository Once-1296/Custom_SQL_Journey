# Results

What MapSQL was measured and tested against, with the commands to repeat each run.

- **[Case studies](case-studies.md)**: seven kinds of application, the layout and features each
  would use, and how MapSQL and SQLite compare on it: where MapSQL fits and where it doesn't.
- **[3.0.0 results](benchmark-3.0.0.md)**: 3.0 against 2.2, SQLite, DuckDB and PostgreSQL, on the
  synthetic suites, a social network, Super User, TPC-H and through each binding.
- **[Benchmarks](benchmarks.md)**: the master benchmark, the same workloads on MapSQL (each layout)
  and SQLite through their C APIs, at 10,000, 100,000 and 1,000,000 rows, with equal durability.
- **[Example apps](apps.md)**: five realistic programs in five languages, measuring what layouts,
  zone maps, transactions and concurrency buy, against SQLite where the language has it built in.
- **[Testing campaigns](testing.md)**: more than 30 million queries compared with SQLite, a crash injected at
  every I/O point, model tests, the privilege matrix, and fuzzing.
