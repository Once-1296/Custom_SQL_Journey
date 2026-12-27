# Examples

## Apps that measure what MapSQL's features buy

Five small programs, one per language, each doing what a real application does and timing it,
on MapSQL and (where the language has one built in) on SQLite. Each checks that every engine gives
the same answers. Download one, or get them all in the release bundle, where they run in place.

| App | Language | Shows | Download |
|---|---|---|---|
| Inventory | Python | A shop's CRUD: orders as atomic transactions that check and take stock; reports on row and column layouts; against `sqlite3` | [python-inventory.zip](downloads/python-inventory.zip) |
| Analytics | JavaScript | Page-view ingestion and dashboards: row layout, column layout with a zone map, and `node:sqlite`, at 100,000 and 1,000,000 events | [js-analytics.zip](downloads/js-analytics.zip) |
| Orders | Go | One writer and four readers at once through `database/sql`; no reader ever sees half an order | [go-orders.zip](downloads/go-orders.zip) |
| Ledger | Rust | Transfers in savepoints under a CHECK constraint: money conserved however many fail | [rust-ledger.zip](downloads/rust-ledger.zip) |
| Bulk loader | C++ | What a commit costs (per row, batched, one transaction), and one report on each layout | [cpp-bulk-loader.zip](downloads/cpp-bulk-loader.zip) |

Their measured results are in [Results: example apps](results/apps.md). Each zip has the app's
README with its command. The Python, JavaScript, Go and Rust apps use the published packages,
which compile MapSQL in; the C++ loader links the release bundle's library (`$MAPSQL` below):

```bash
pip install mapsql && python3 load_test.py                       # python-inventory
npm install @once-1296/mapsql && node analytics.js                          # js-analytics
go mod tidy && go run .                                          # go-orders
cargo run --release                                              # rust-ledger
export MAPSQL=/path/to/mapsql-2.2.0-linux-x86_64 LD_LIBRARY_PATH=$MAPSQL/lib
c++ -std=c++20 -O2 loader.cpp -I$MAPSQL/include -L$MAPSQL/lib -lmapsql -o loader && ./loader
```

## The shop, in every language

The same program six times, a shop's customers and orders, checked against one expected output
embedded and against a server on every build: [all six](downloads/shop-examples.zip), or read
them on each [language's page](languages/index.md).
