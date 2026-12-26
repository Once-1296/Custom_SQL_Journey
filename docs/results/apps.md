# Example apps: results

Each [example app](../examples.md) measures one kind of application, on MapSQL and, where its
language has one built in, on SQLite, and checks that every engine gives the same answers. These
are the numbers measured for the 2.0.0 release, by `examples/apps/run_all.sh` on one machine (an
Intel Core i5-13450HX laptop, files on its NVMe SSD). The ratios matter more than the absolute
numbers.

## What they show

| App | The finding | Measured |
|---|---|---|
| JavaScript analytics, 1,000,000 page views | **A zone map keeps a dashboard fast as data grows.** "The last hour by page" takes the same time at 100,000 and 1,000,000 events on the column layout with a zone map, while a scan (row layout, no index) grows tenfold. | column + zone map 8.4 → 7.9 ms; row 9.8 → 81.5 ms; node:sqlite with a B-tree index 15.1 ms |
| JavaScript analytics | **Column scans beat SQLite at dashboard aggregates.** "Views by country" reads two columns of every row. | 107 ms vs node:sqlite 260 ms at 1,000,000 events (**2.4×**); 9.6 vs 24.3 ms at 100,000 |
| Python inventory, 20,000 orders | **Reports are faster on MapSQL; order taking is faster on SQLite.** Each order is a transaction of several single-row statements, SQLite's strength. | sales report 4.7 ms vs 9.0 ms (**1.9×**); orders 1,224/s vs 1,911/s (SQLite 1.6×) |
| C++ bulk loader, 1,000,000 readings | **Transactions decide write throughput.** Every commit waits for the disk. | a commit per row 1,094 rows/s; batches of 1,000 49,000 rows/s (**45×**); one transaction 53,000 rows/s |
| C++ bulk loader | **The column layout speeds up a report on one column.** | 89.7 ms vs 113.9 ms on the row layout (1.27×) |
| Go orders, 10 seconds | **Readers never wait for the writer, and never see half an order.** One writer places orders while four readers report from snapshots. | 3,697 orders (370/s, each synced), 7,435 reports (744/s) at the same time, 0 torn, 0 retries |
| Rust ledger, 50,000 transfers | **Savepoints undo one failed step and keep the batch.** A CHECK constraint refuses overdrafts. | 42,742 done and 7,258 refused at 10,894/s; the money adds up exactly |

Ingest is SQLite's: node:sqlite loads events 14 to 17 times faster, and that gap is the same one the
[benchmarks](benchmarks.md) show for bulk loading.

--8<-- "examples/apps/python-inventory/RESULTS.md"

--8<-- "examples/apps/js-analytics/RESULTS.md"

--8<-- "examples/apps/go-orders/RESULTS.md"

--8<-- "examples/apps/rust-ledger/RESULTS.md"

--8<-- "examples/apps/cpp-bulk-loader/RESULTS.md"
