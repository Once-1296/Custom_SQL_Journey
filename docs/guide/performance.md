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

**Keep the cache big enough.** Each connection caches up to 2,048 pages (8 MiB at the default
4 KiB pages; `DatabaseOptions::cache_pages`). A transaction bigger than the cache still works: its
pages go to the log early.

**Mind what's young.** MapSQL's single-row path (parse, bind, plan, execute) costs several
microseconds; SQLite's costs well under one. For many tiny statements SQLite is faster;
MapSQL's vectorized executor wins on scans and aggregates.
