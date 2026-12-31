# Example apps

Five small programs that use MapSQL the way real applications do, each in another of its
languages, each measuring what it does so you can see where MapSQL's features pay off: and, just
as honestly, where SQLite is faster. Every app checks that it gets the same answers on every
engine it compares.

| App | Language | What it shows |
|---|---|---|
| [python-inventory](python-inventory/) | Python (DB-API) | A shop's CRUD: each order an atomic transaction that checks and takes stock; reports. The same code on MapSQL and `sqlite3`. |
| [js-analytics](js-analytics/) | JavaScript (Node) | Page-view analytics: ingest in batches, dashboard queries over time windows. Row layout, column layout with a zone map, and `node:sqlite`, at 100,000 and 1,000,000 events. |
| [go-orders](go-orders/) | Go (`database/sql`) | Concurrency: one writer placing orders while readers run reports from snapshots, never seeing half an order. |
| [rust-ledger](rust-ledger/) | Rust | Correctness under failure: transfers in savepoints, a CHECK constraint refusing overdrafts, money conserved. |
| [cpp-bulk-loader](cpp-bulk-loader/) | C++ | What a commit costs (per row, batched, one transaction), and the same report on each layout. |

## Running them

Each app's README has its command. The Python, JavaScript, Go and Rust apps use the published
packages, which compile MapSQL in; the C++ loader uses the release bundle's library
(`mapsql-3.0.0-<system>.tar.gz`, where these apps also are):

```bash
cd python-inventory && pip install mapsql && python3 load_test.py
cd js-analytics     && npm install @once-1296/mapsql && node analytics.js
cd go-orders        && go mod tidy && go run .
cd rust-ledger      && cargo run --release
export MAPSQL=/path/to/the/bundle LD_LIBRARY_PATH=$MAPSQL/lib
cd cpp-bulk-loader  && c++ -std=c++20 -O2 loader.cpp -I$MAPSQL/include -L$MAPSQL/lib -lmapsql -o loader && ./loader
```

`run_all.sh` runs them all and rewrites each `RESULTS.md`, which holds the numbers measured for
the release. Run the apps on a real disk: they sync every commit, which is free (and the numbers
meaningless) on a `tmpfs` such as `/tmp` on many Linux systems.
