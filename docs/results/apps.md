# Example apps: results

Each [example app](../examples.md) measures one kind of application, on MapSQL and, where its
language has one built in, on SQLite, and checks that every engine gives the same answers. These
are the numbers measured after Part 12 (2026-12-27, not released yet), by
`examples/apps/run_all.sh` on one machine (an Intel Core i5-13450HX laptop, files on its NVMe
SSD); the Go app's are from its own run, since in the full run it starts while the disk is still
busy with the JavaScript app's million writes. The ratios matter more than the absolute numbers.

## What they show

| App | The finding | Measured |
|---|---|---|
| JavaScript analytics, 1,000,000 page views | **A zone map keeps a dashboard fast as data grows.** "The last hour by page" takes the same time at 100,000 and 1,000,000 events on the column layout with a zone map, while a scan (row layout, no index) grows sixfold. | column + zone map 3.39 → 2.97 ms; row 5.91 → 37.4 ms; node:sqlite with a B-tree index 15.5 ms |
| JavaScript analytics | **Column scans beat SQLite at dashboard aggregates.** "Views by country" reads two columns of every row. | 53 ms vs node:sqlite 260 ms at 1,000,000 events (**4.9×**); 5.2 vs 24.3 ms at 100,000 (4.7×) |
| Python inventory, 20,000 orders | **Orders and reports are faster on MapSQL; looking up one order's total is faster on SQLite.** Each order is a synced transaction of several single-row statements. | orders 1,307/s vs 564/s (**2.3×**); sales report 1.79 ms vs 9.23 ms (**5.2×**); order totals 116 k/s vs 170 k/s (SQLite 1.5×). At 2,000 orders SQLite takes orders faster (1,241/s vs 816/s) |
| C++ bulk loader, 1,000,000 readings | **Transactions decide write throughput.** Every commit waits for the disk. | a commit per row 1,406 rows/s; transactions of 1,000 155,874 rows/s (**111×**); one transaction 184,118 rows/s |
| C++ bulk loader | **The column layout speeds up a report on one column.** | 19.5 ms vs 91.5 ms on the row layout (**4.7×**) |
| Go orders, 10 seconds | **Readers never wait for the writer, and never see half an order.** One writer places orders while four readers report from snapshots. | 4,069 orders (407/s, each synced), 7,826 reports (783/s) at the same time, 0 torn, 0 retries |
| Rust ledger, 50,000 transfers | **Savepoints undo one failed step and keep the batch.** A CHECK constraint refuses overdrafts. | 42,742 done and 7,258 refused at 10,329/s; the money adds up exactly |

Ingest is still SQLite's here: node:sqlite loads events 2.5 to 3.6 times faster than the row
layout and 8 to 11 times faster than the column layout, because the JavaScript binding has no batch
call yet. Through the C API's batches, which Python's `executemany` uses too, MapSQL loads as
fast as SQLite when each commit takes a thousand rows (see the [benchmarks](benchmarks.md)).

--8<-- "examples/apps/python-inventory/RESULTS.md"

--8<-- "examples/apps/js-analytics/RESULTS.md"

--8<-- "examples/apps/go-orders/RESULTS.md"

--8<-- "examples/apps/rust-ledger/RESULTS.md"

--8<-- "examples/apps/cpp-bulk-loader/RESULTS.md"
