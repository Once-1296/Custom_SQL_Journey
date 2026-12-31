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

**Parallel queries.** A GROUP BY, an aggregate or an `ORDER BY ... LIMIT` over a full scan of at
least 16 row groups (32,768 rows at the default size) splits the scan among threads, one per core
by default (`?threads=N` in the URI, `DatabaseOptions::threads`). Since 3.0 the filters,
projections, functions and hash-join probes between the aggregate and its scan run on every
thread too, and a join's build side is read in parallel the same way. Each thread takes chunks of
8 row groups, and the chunks are merged in their order, so groups and rows come out in the same
order and counts, integer and DECIMAL sums, min and max are exactly a one-thread scan's; REAL
and DOUBLE sums and averages can differ in the last digits. Only scans of columns stored a column
or two to a group (the column layout) are split: a row group of a row-format or PAX group is many
pages, each through the connection's cache that the threads share, and those scans didn't gain.
It doesn't happen inside a transaction that has written, through an index or a zone map, or with
subqueries or DISTINCT in the query's filters, groups or aggregates. How the planner rewrites a
query first is in [Query planner](../internals/planner.md).

**Write queries the planner can rewrite.** A correlated `EXISTS`, `NOT EXISTS` or scalar
aggregate whose correlation is `inner = outer` equalities becomes a join and runs once; other
correlated subqueries run once per outer row. Joins are ordered by table size whatever the order
of `FROM`. `ORDER BY ... LIMIT` on the columns of a B+tree index (after the ones the `WHERE` pins)
reads in index order and stops early: index `(user_id, created)` for "a user's latest 20". Check
with `EXPLAIN`.

**Limit how long a statement runs.** `?statement_timeout=MS` (or `mapsql_statement_timeout`)
stops a statement that runs longer with `MAPSQL_INTERRUPTED`, and `mapsql_interrupt` stops one from
another thread. `mapsqld` limits each statement to 60 s by default (`--statement-timeout`).

**Give space back with `VACUUM`.** Deleted rows leave free pages that new rows reuse, but the file
doesn't shrink by itself. `VACUUM` writes the tables again at the front of the file and cuts off
the free end; it also gives tables made by MapSQL 2.0 the smaller records of 2.1. It rewrites
every row, so run it when the database is quiet.

**Know where it stands.** In 3.0 MapSQL is level with SQLite on lookups at a million rows and
ahead on commits, scans, aggregates and time ranges; SQLite still loads data 2–5 times faster and
reads a range of keys 1.6 times faster, and PostgreSQL deletes many rows faster. DuckDB is faster
on warehouse-style analytics over big joins, especially on many cores. On a social network's
reads (feeds, timelines, trending) MapSQL is the fastest of the five engines measured on most
queries. [The 3.0.0 results](../results/benchmark-3.0.0.md) have every number, and
[Case studies](../results/case-studies.md) compares MapSQL and SQLite application by application.
