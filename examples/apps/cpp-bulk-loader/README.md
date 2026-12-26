# C++ bulk loader

Loading a wide table (sensor readings, eleven columns) three ways, and reading it back on each
layout.

```bash
c++ -std=c++20 -O2 loader.cpp -I$MAPSQL/include -L$MAPSQL/lib -lmapsql -o loader
./loader [ROWS]      # default 200000
```

- **A commit per row** (sampled on 2,000 rows): every commit waits for the disk.
- **One transaction**, and **transactions of 1,000 rows**: the disk is waited for once (or once per
  thousand).
- **The report** reads three of the eleven columns: on a table bigger than the cache, the column
  layout reads only those three, the row layout every byte of every row.

It uses the C++ wrapper's `Database::Transaction` and `mapsql::cpp::Transaction`.
Results: [RESULTS.md](RESULTS.md).
