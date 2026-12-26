# MapSQL

**A SQL database whose physical storage layout you choose.** Each table can be stored by rows,
by columns, or anything in between (column groups, PAX), described by a small JSON layout map,
while queries stay plain SQL. Around that idea, MapSQL is a complete database written from
scratch in C++20 with no dependencies: ACID transactions over a write-ahead log, B+tree, hash and
zone-map indexes, a scripting language, users, roles and privileges, an encrypted client–server
protocol, and bindings for C, C++, Python, JavaScript, Go and Rust.

```sql
CREATE TABLE events (id BIGINT PRIMARY KEY, kind TEXT, at TIMESTAMP, payload TEXT)
  WITH LAYOUT '{"layout": "hybrid",
                "groups": [{"columns": ["id", "kind", "at"]},
                           {"columns": ["payload"], "format": "column"}]}';
CREATE INDEX events_at ON events USING zonemap (at);

BEGIN;
INSERT INTO events VALUES (1, 'signup', CAST('2026-12-26 10:00:00' AS TIMESTAMP), '{"plan": "free"}');
COMMIT;

SELECT kind, count(*) FROM events
WHERE at BETWEEN CAST('2026-12-26 00:00:00' AS TIMESTAMP) AND CAST('2026-12-27 00:00:00' AS TIMESTAMP)
GROUP BY kind;
```

<div class="grid cards" markdown>

- **[Getting started](getting-started.md)**: download the release, open a database, run
  your first queries in the shell or a language.
- **[Guides](guide/layouts.md)**: layouts, indexes, transactions, scripting, users and
  privileges, the server, performance.
- **[Languages](languages/index.md)**: a guide per binding, with complete programs.
- **[Examples](examples.md)**: five downloadable apps that measure what each feature buys.
- **[Results](results/index.md)**: the benchmark against SQLite, the apps' numbers, and the
  testing campaigns.
- **[Reference](reference/statements.md)**: the language, the C API, the server and the
  storage format, byte by byte.

</div>

## What it does

| | |
|---|---|
| **Layouts** | `row`, `column`, `pax` or `hybrid`, per table, with `plain` or `dict` encodings; `ALTER TABLE … SET LAYOUT` rewrites a table into another. [Guide](guide/layouts.md) |
| **SQL** | Joins of every kind, subqueries (correlated too), `GROUP BY`/`HAVING`, set operations, CTEs, views, `CASE`, `LIKE` (window functions aren't there yet); `PRIMARY KEY`, `UNIQUE`, `CHECK`, `FOREIGN KEY` with cascades. Compared with SQLite on 18 million random queries. |
| **Transactions** | `BEGIN`, `COMMIT`, `ROLLBACK`, savepoints; one writer with snapshot readers (serializable); a page-level write-ahead log, checkpoints and crash recovery, checked by crashing at every one of 26,456 I/O points. [Guide](guide/transactions.md) |
| **Indexes** | B+tree, hash (linear hashing) and zone maps, chosen by the optimizer and kept by every change. [Guide](guide/indexes.md) |
| **Scripting** | Variables, `IF`, `WHILE`, `FOR`, `TRY … CATCH`, functions and procedures stored in the database. [Guide](guide/scripting.md) |
| **Security** | Users (SCRAM-SHA-256), roles, `GRANT`/`REVOKE` on tables, columns and the database, view owner rights; an encrypted protocol (Noise NX with X25519 and ChaCha20-Poly1305). [Guide](guide/access-control.md) |
| **Anywhere** | Embedded in your process (`file:shop.db`) or over the network (`mapsql://ada@host/shop`), through one C API that every binding uses. |

## How it compares

Measured against SQLite 3.55.0 on a million rows, with the same durability
([every number](results/benchmarks.md)):

- **2.5× faster at grouped aggregation** (column layout), and **2× faster at synced commits**.
- **Zone maps make a time window 141× faster** than a scan, an index makes a lookup 2,300×
  faster, and the speedups grow with the table.
- **In the [example apps](results/apps.md)**, a dashboard's "last hour" query stays at 8 ms from
  100,000 to 1,000,000 events thanks to a zone map (SQLite with an index: 15 ms), and a report
  over every row runs 2.4× faster than on SQLite.
- **SQLite is faster at single-row work**: 7× at key lookups, 18× at bulk loading. MapSQL is
  young; its strengths are scans, aggregates, layouts and commits.

## The project

MapSQL is version 2 of *Custom SQL Journey*, a learning project that became a database people can
use. Version 1 (`bsql`) and its story live on at [the v1 site](../). The
[roadmap](https://github.com/Once-1296/Custom_SQL_Journey/blob/v2/part_11/ROADMAP.md) records every
part and every decision; [Decisions](decisions.md) collects them.
