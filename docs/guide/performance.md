# Performance

What makes MapSQL fast or slow, from the [benchmark](../results/benchmarks.md) and the
[example apps](../results/apps.md).

**Commit in batches.** Every commit waits for the disk (a sync of the write-ahead log), so a few
hundred to a couple of thousand commits a second is the ceiling on a fast SSD. Loading data
inside one transaction, or transactions of a thousand rows, is tens of times faster.

**Prepare once, run many times.** Prepared statements (and the bindings' `executemany`, `run`,
`Exec` with arguments) keep their plan between runs: later runs skip parsing, binding and
planning.

**Load in batches.** `mapsql_add_batch` and `mapsql_run_batch` (Python's `executemany`, C++'s
`AddBatch` and `RunBatch`) run an `INSERT ... VALUES (?, ...)` for a thousand rows in one go,
several times faster than a statement per row.

**Store tables for their queries.** Analytics over a few columns of wide tables: `USING COLUMN`
or `PAX`. Lookups and updates of whole rows: `row`. Both: `hybrid`. See
[Choosing a layout](layouts.md).

**Index what you look up.** A B+tree for keys and ranges, hash for exact keys, a zone map for
columns that grow in order. Every index costs on every write, so index what queries need.

**Keep the cache big enough.** Each connection caches up to 16,384 pages (64 MiB at the default
4 KiB pages); `?cache_pages=N` in the URI (or `DatabaseOptions::cache_pages`) changes it. Lookups
slow down once a table is several times bigger than the cache. A transaction bigger than the
cache still works: its pages go to the log early.

**Parallel scans.** A GROUP BY or an aggregate over a full scan of at least 16 row groups (32,768
rows at the default size) splits the scan among threads, one per core by default (`?threads=N`
in the URI, `DatabaseOptions::threads`). Each thread aggregates chunks of 8 row groups, and the
chunks are merged in their order, so groups come out in the same order and counts, integer and
DECIMAL sums, min and max are exactly a one-thread scan's; REAL and DOUBLE sums and averages can
differ in the last digits. Only scans of columns stored a column or two to a group (the column
layout) are split: a row group of a row-format or PAX group is many pages, each through the
connection's cache that the threads share, and those scans didn't gain. It doesn't happen inside
a transaction that has written, through an index or a zone map, or with subqueries, functions or
DISTINCT in the query's filters, groups or aggregates.

**Give space back with `VACUUM`.** Deleted rows leave free pages that new rows reuse, but the file
doesn't shrink by itself. `VACUUM` writes the tables again at the front of the file and cuts off
the free end; it also gives tables made by MapSQL 2.0 the smaller records of 2.1. It rewrites
every row, so run it when the database is quiet.

**Mind what's young.** On a small table a prepared lookup runs at about two thirds of SQLite's
rate (422 k against 616 k a second at 10,000 rows), but at a million rows it is 3.6 times slower,
and SQLite loads data in one transaction 2.5 times faster. MapSQL's vectorized executor, layouts, zone maps and per-group
totals win on scans, aggregates and time ranges; [Case studies](../results/case-studies.md)
compares the two application by application.
