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

They are in the release bundle (`mapsql-2.0.0-linux-x86_64.tar.gz`) next to MapSQL itself, and
each app's README has its command. From the bundle's folder:

```bash
export MAPSQL=$PWD LD_LIBRARY_PATH=$PWD/lib
cd examples/apps/python-inventory && PYTHONPATH=$MAPSQL/python python3 load_test.py
cd examples/apps/js-analytics     && MAPSQL_NODE=$MAPSQL/node node analytics.js
cd examples/apps/go-orders        && CPATH=$MAPSQL/include LIBRARY_PATH=$MAPSQL/lib go run .
cd examples/apps/rust-ledger      && MAPSQL_LIB_DIR=$MAPSQL/lib cargo run --release
cd examples/apps/cpp-bulk-loader  && c++ -std=c++20 -O2 loader.cpp -I$MAPSQL/include -L$MAPSQL/lib -lmapsql -o loader && ./loader
```

`run_all.sh` runs them all and rewrites each `RESULTS.md`, which holds the numbers measured for
the release. Run the apps on a real disk: they sync every commit, which is free (and the numbers
meaningless) on a `tmpfs` such as `/tmp` on many Linux systems.
