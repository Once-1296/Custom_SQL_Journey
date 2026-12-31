# Where MapSQL fits: case studies

MapSQL is an embedded SQL database, like SQLite: a library and a file, with a server when several
machines need it. What sets it apart is the **layout map**: each table says, in a few lines of
JSON, whether its rows are stored together (row), its columns apart (column), both within a page
(PAX), or some columns one way and the rest the other (hybrid). Queries stay plain SQL whatever
the layout, so one database can hold a row table for orders, a column table for events and a
hybrid table for wide records.

This page takes seven kinds of application, says which layout and features each would use, and
gives what was measured for it against SQLite 3.55.0 on the same machine, both engines syncing
every commit. The numbers come from the [benchmarks](benchmarks.md) (`mapsql_bench`, a million
rows unless said otherwise) and the [example apps](apps.md); each case ends with a verdict.

!!! note "Measured on 2.1"
    The numbers below are 2.1's. 3.0 is faster on every workload (median 1.7×) and level with
    SQLite on lookups, so the verdicts that went to SQLite on single-row work are closer now; a
    social network, the case 3.0 was tuned for, is measured against SQLite, DuckDB and PostgreSQL
    in [the 3.0.0 results](benchmark-3.0.0.md#a-social-network).

## At a glance

| Application | MapSQL setup | Against SQLite | Fits? |
|---|---|---|---|
| [Sensor and IoT telemetry](#1-sensor-and-iot-telemetry) | Column layout, zone map on time, batches | Quarter summaries **53×**, reports **5×**, retention **2.2×** faster; ingest as fast (**1.4×** on the row layout) | **Yes, best fit** |
| [Embedded analytics dashboard](#2-an-analytics-dashboard-inside-an-app) | Column layout, zone map | Dashboard queries **4.6–5.2×** faster; ingest 2.5× slower | **Yes** |
| [Wide business records](#3-wide-records-orders-with-forty-eight-columns) | Hybrid or column layout | Reports **2.4–10.6×** faster; fetching one order 27–44× slower at a million | **Yes, for reporting** |
| [Small business app](#4-a-small-business-app-orders-and-reports) | Row or column tables | Orders **2.3×**, sales report **2.7–5.2×** faster; order lookups 1.5× slower | **Yes** |
| [Durable event log](#5-a-durable-log-every-commit-synced) | Row layout, a commit per event | **2.1–2.3×** more synced commits per second | **Yes** |
| [Loading millions of rows](#6-loading-millions-of-rows) | Row layout, batches | As fast with a commit per 1,000 rows; 2.8× slower in one transaction; file 1.5× bigger | **Usable**; SQLite for one-off loads |
| [High-rate key lookups](#7-a-key-value-or-profile-service) | Row layout, B+tree | 3.6–7.2× slower at a million rows | **No: use SQLite** |

## 1. Sensor and IoT telemetry

**The application.** Thousands of sensors report readings; a service stores them, dashboards show
the last hour and the last quarter, an alarm job counts out-of-range values, and readings older
than a year are deleted every night.

**The setup.** The events table uses the column layout with a zone map on its time column (SQLite
gets an ordinary index on it):

```sql
CREATE TABLE events (ts BIGINT NOT NULL, sensor BIGINT NOT NULL, value DOUBLE,
                     kwh DECIMAL(12, 3), status TEXT) USING COLUMN;
CREATE INDEX events_ts ON events USING zonemap (ts);
```

Events arrive in batches through `mapsql_add_batch`/`mapsql_run_batch` (or Python's
`executemany`), a commit per batch of a thousand. A dashboard asks, for instance,
`SELECT count(*), max(value), sum(kwh) FROM events WHERE ts BETWEEN ? AND ?`.

**What was measured** (`mapsql_bench --suite timeseries`, 1,000,000 events):

| Work | MapSQL column | MapSQL row | SQLite | Column against SQLite |
|---|---:|---:|---:|---:|
| Ingest, a batch of 1,000 a commit (rows/s) | 394 k | 578 k | 410 k | about the same |
| A quarter's events, peak and energy (queries/s) | 3,160 | 2,390 | 59.2 | **53×** |
| A quarter's report by sensor (queries/s) | 79.7 | 46.8 | 15.8 | **5.0×** |
| Average and alarms of a quarter (queries/s) | 266 | 89.5 | 76.1 | **3.5×** |
| Average of the last 1% (queries/s) | 4,300 | 1,700 | 2,000 | **2.2×** |
| Retention: delete the oldest tenth (rows/s) | 2.17 M | 3.44 M | 980 k | **2.2×** |

**Why.** Rows arrive in time order, so the time column's zone map tells a query which row groups
hold a quarter. Where every row of a group passes the filter, `count`, `min`, `max` and `sum` come
from totals kept per group instead of from its rows: that is the 53×. The column layout reads only
the columns a query names, and retention marks whole row groups deleted with one bitmap write each.
The row layout ingests and deletes faster (1.4× and 3.5× SQLite's rates) but answers the queries
more slowly; the column layout is the choice when the dashboards matter most.

**Verdict: the best fit.** Time-ordered data, summaries over ranges and bulk retention are what
the layout map, zone maps and per-group totals were built for.

## 2. An analytics dashboard inside an app

**The application.** A desktop or Node.js app records page views and shows a dashboard: the last
hour by page, views by country, the slowest pages.

**The setup.** The JavaScript binding, the events table in the column layout with a zone map on
the time.

**What was measured** (the [JavaScript analytics app](apps.md), against node:sqlite):

| At 1,000,000 page views | MapSQL column | node:sqlite | |
|---|---:|---:|---:|
| The last hour by page | 2.97 ms | 15.5 ms | **5.2×** |
| Views by country | 53 ms | 260 ms | **4.9×** |
| Slow pages | 17.7 ms | 81.6 ms | **4.6×** |
| Ingest (events/s) | 66 k (row: 219 k) | 540 k | SQLite 2.5× |

"The last hour" stays at about 3 ms from 100,000 to 1,000,000 events, because the zone map skips
everything older; a scan grows with the table.

**Verdict: a good fit** where the data is read far more than it is written. The JavaScript binding
has no batch call yet, which is why ingest trails.

## 3. Wide records: orders with forty-eight columns

**The application.** An order system whose `orders` table has 48 columns: eight hot ones (id,
customer, status, items, priority, region, total, placed) and forty details that are only shown
on an order's page. Screens read and update the hot columns one order at a time; reports scan a
few of them for every order (revenue by region, revenue of shipped orders).

**The setup.** A hybrid layout with two row-format groups: the hot columns in one, the details in
the other, so that nothing reads the details unless it asks for them. Shortened to three details:

```sql
CREATE TABLE orders (id BIGINT PRIMARY KEY, customer BIGINT, status TEXT, items INTEGER,
                     priority INTEGER, region TEXT, total DECIMAL(12, 2), placed BIGINT,
                     d1 TEXT, d2 TEXT, d3 TEXT)
  WITH LAYOUT '{"layout": "hybrid", "groups": [
    {"columns": ["id", "customer", "status", "items", "priority", "region", "total", "placed"]},
    {"columns": ["d1", "d2", "d3"]}]}';
```

**What was measured** (`mapsql_bench --suite wide`):

| Work | MapSQL hybrid | MapSQL column | MapSQL row | SQLite |
|---|---:|---:|---:|---:|
| Revenue by region, 1 M orders (rows/s) | 10.1 M (**4.3×**) | 24.6 M (**10.6×**) | 2.14 M | 2.33 M |
| Revenue of shipped orders, 1 M (rows/s) | 10.4 M (**2.4×**) | 25.9 M (**5.9×**) | 2.12 M | 4.35 M |
| Update an order's status, 100 k (rows/s) | 18.7 k | 4.7 k | 21.3 k | 17.4 k |
| Fetch an order's hot columns, 100 k (queries/s) | 110 k | 81 k | 94 k | 386 k |
| Fetch an order's hot columns, 1 M (queries/s) | 6.2 k | 5.7 k | 10.3 k | 275 k |

**Why.** A query reads only the column groups holding the columns it names. With the hybrid
layout a report reads eight columns' records instead of 48, and a screen still finds an order's
hot columns together on one page; the column layout reads only the two or three columns a report
names, which is fastest when nothing is read one order at a time.

**Verdict: a fit for reporting over wide tables**, and the case the layout map exists for: one
table serves both kinds of work, and at 100,000 orders the row and hybrid layouts update an
order's status as fast as SQLite. Fetching single orders is SQLite's, by 3.5× at 100,000 orders
and 27–44× at a million, where MapSQL's lookups read more pages than SQLite's (see
[case 7](#7-a-key-value-or-profile-service)).

## 4. A small business app: orders and reports

**The application.** An inventory app takes orders (each a transaction of a few statements,
synced), shows order totals, and runs a sales report.

**What was measured** (the [Python inventory app](apps.md), 20,000 orders, against sqlite3):

| Work | MapSQL row | MapSQL column | sqlite3 | |
|---|---:|---:|---:|---:|
| Orders (synced transactions/s) | 1,307 | 1,033 | 564 | **2.3×** |
| Sales report | 3.36 ms | 1.79 ms | 9.23 ms | **2.7–5.2×** |
| Order totals (lookups/s) | 116 k | 79 k | 170 k | SQLite 1.5× |

**Verdict: a fit.** MapSQL's commits wait for one sync of the log, and its prepared statements keep
their plans, so small transactions keep up; reports are several times faster. At 2,000 orders,
with a smaller database, SQLite takes orders faster (1,241/s against 816/s).

## 5. A durable log: every commit synced

**The application.** An audit trail, a job queue or a payments log, where each event must be on
disk before the caller goes on.

**What was measured** (`mapsql_bench`, "insert, a commit each"; the [Go orders app](apps.md)):

| Work | MapSQL | SQLite | |
|---|---:|---:|---:|
| Synced commits of one row, 10 k to 1 M rows (commits/s) | 1,600–1,700 | 746–805 | **2.1–2.3×** |
| Go: orders placed while four readers report | 407/s, 783 reports/s, 0 torn | | |

**Why.** A commit appends the changed pages to the write-ahead log and waits for one `fdatasync`.
Readers work from snapshots, so reports never wait for the writer and never see half an order.

**Verdict: a fit**, from one process (or through `mapsqld`).

## 6. Loading millions of rows

**The application.** A company with millions of customers loads its customer list (ten columns,
a primary key) into a local database: once, in one transaction, or from a feed that commits every
thousand rows.

**What was measured** (files after closing):

| 1,000,000 customers | MapSQL row, batches | MapSQL row | SQLite |
|---|---:|---:|---:|
| One transaction | 2.56 s | 5.25 s | 0.93 s |
| A commit every 1,000 rows | **3.33 s** | 6.30 s | 3.34 s |
| File | 162 MB | 162 MB | 108 MB |

At 5,000,000: 14.3 s in one transaction and 17.6 s with a commit every thousand rows, and
821 MB, against SQLite's 4.3 s, 14.6 s and 552 MB.

**Verdict: usable.** Fed a thousand rows a commit, batches keep up with SQLite. A one-off load in
one transaction takes 2.8 times as long, and the file is half as big again: SQLite's B-tree pages
are denser. Records written since 2.1 are a tenth smaller than 2.0's (`VACUUM` converts an older
file: a million customers, 200 MB to 162 MB in 4.6 s). If the data is then mostly scanned, the
column layout's reports make up for the load.

## 7. A key-value or profile service

**The application.** A service answers "get user by id" thousands of times a second.

**What was measured** (`mapsql_bench`, 1,000,000 rows):

| Work | MapSQL | SQLite | |
|---|---:|---:|---:|
| Lookup by primary key (queries/s) | 81.0 k (row) | 290 k | SQLite 3.6× |
| Lookup with a secondary index (queries/s) | 125 k (row) | 905 k | SQLite 7.2× |
| A range of 100 keys (queries/s) | 21.4 k | 101 k | SQLite 4.7× |
| Update by key (rows/s) | 17.4 k | 20.9 k | SQLite 1.2× |

At 10,000 rows the gap is small (422 k against 616 k lookups a second). It grows once the table
is several times bigger than the cache: both engines find the key in an index and then fetch the
row, and MapSQL's fetch goes through its row group's list of pages, which takes more page reads
than SQLite's descent of its table's B-tree.

**Verdict: not a fit** for a service that lives on lookups. Use SQLite, or a key-value store.

## How to choose

- **Mostly scans, summaries and time ranges:** MapSQL, with the column layout and a zone map.
- **Wide tables read both ways:** MapSQL, with a hybrid layout.
- **Many small synced transactions with reports beside them:** MapSQL.
- **Mostly point lookups at scale, or a one-off bulk load into the smallest file:** SQLite.
- **Several processes on the same file:** SQLite, which locks the file between processes. MapSQL
  allows one process per file: run `mapsqld` and connect to it instead.

Every number here was measured on one laptop (an Intel Core i5-13450HX, files on an NVMe SSD,
Linux); yours will differ, and the ratios matter more than the absolute numbers. The
[benchmarks](benchmarks.md) say how to run them yourself.
