---
hide:
  - navigation
  - toc
---

<div class="mapsql-hero" markdown>

# MapSQL

**A SQL database whose physical storage layout you choose.** Each table is stored by rows, by
columns, or anything in between, described by a small JSON *layout map*, while queries stay
plain SQL. Around that idea sits a complete database written from scratch in C++20 with no
dependencies.

[Get started](getting-started.md){ .md-button .md-button--primary }
[See the benchmarks](results/benchmarks.md){ .md-button }
[Source on GitHub](https://github.com/Once-1296/Custom_SQL_Journey){ .md-button }

<div class="mapsql-badges"><span>ACID transactions</span><span>B+tree · hash · zone maps</span><span>scripting</span><span>users and privileges</span><span>embedded or client–server</span><span>six languages</span></div>

</div>

=== "Python"

    ```bash
    pip install mapsql
    ```

    ```python
    import mapsql
    db = mapsql.connect("file:shop.db")
    ```

=== "JavaScript"

    ```bash
    npm install @once-1296/mapsql        # or: bun add @once-1296/mapsql · deno add npm:@once-1296/mapsql
    ```

    ```js
    const { Database } = require('@once-1296/mapsql');
    const db = Database.open('file:shop.db');
    ```

=== "Rust"

    ```bash
    cargo add mapsql
    ```

    ```rust
    let db = mapsql::Connection::open("file:shop.db")?;
    ```

=== "Go"

    ```bash
    go get github.com/Once-1296/Custom_SQL_Journey/bindings/go/v2
    ```

    ```go
    db, err := sql.Open("mapsql", "file:shop.db")
    ```

=== "C and C++"

    Download the bundle for your platform (the shell, the server, the library and its headers)
    or the one-file amalgamation from the
    [latest release](https://github.com/Once-1296/Custom_SQL_Journey/releases/latest).

    ```c
    mapsql_db *db;
    mapsql_open("file:shop.db", NULL, &db);
    ```

Every package compiles MapSQL in: there is nothing else to install. The same URI opens a file in
your process or a server over the network (`mapsql://ada@db.example.com/shop`).

## One table, four ways to store it

```sql
CREATE TABLE orders (id BIGINT PRIMARY KEY, status TEXT, amount DECIMAL(10, 2), note TEXT)
  WITH LAYOUT '{"layout": "hybrid",
                "groups": [{"columns": ["id", "status"]},
                           {"columns": ["amount"], "format": "column"},
                           {"columns": ["note"], "format": "column"}]}';
```

<div class="layout-strip">
<div class="layout-card"><svg viewBox="0 0 120 64" aria-hidden="true"><rect class="g1" x="4" y="4" width="112" height="16" rx="3"/><rect class="g1" x="4" y="24" width="112" height="16" rx="3"/><rect class="g1" x="4" y="44" width="112" height="16" rx="3"/></svg><b>row</b><small>Whole rows together: fast to fetch or change one row.</small></div>
<div class="layout-card"><svg viewBox="0 0 120 64" aria-hidden="true"><rect class="g1" x="4" y="4" width="34" height="56" rx="3"/><rect class="g2" x="43" y="4" width="34" height="56" rx="3"/><rect class="g3" x="82" y="4" width="34" height="56" rx="3"/></svg><b>column</b><small>Each column on its own: scans read only what a query names.</small></div>
<div class="layout-card"><svg viewBox="0 0 120 64" aria-hidden="true"><rect class="g1" x="4" y="4" width="73" height="16" rx="3"/><rect class="g1" x="4" y="24" width="73" height="16" rx="3"/><rect class="g1" x="4" y="44" width="73" height="16" rx="3"/><rect class="g2" x="82" y="4" width="34" height="56" rx="3"/></svg><b>hybrid</b><small>Column groups you choose: hot columns together, the rest apart.</small></div>
<div class="layout-card"><svg viewBox="0 0 120 64" aria-hidden="true"><rect class="cell" x="2" y="2" width="116" height="60" rx="5"/><rect class="g1" x="8" y="8" width="32" height="48" rx="3"/><rect class="g2" x="44" y="8" width="32" height="48" rx="3"/><rect class="g3" x="80" y="8" width="32" height="48" rx="3"/></svg><b>pax</b><small>Columns as mini-pages inside each page: scans and lookups both do well.</small></div>
</div>

`SHOW LAYOUT orders` prints the effective map, and `ALTER TABLE orders SET LAYOUT …` rewrites the
table into another. [Choosing a layout](guide/layouts.md) says which fits what.

## How it compares

Measured against SQLite on the same machine, with the same durability (every commit synced), at a
million rows:

<!-- chart headlines -->

<!-- chart versus-home -->

SQLite stays faster at single-row work on big tables (lookups by key, bulk loading in one
transaction). MapSQL's strengths are scans, aggregates, time ranges, layouts and commits:
[every number](results/benchmarks.md), and [where MapSQL fits](results/case-studies.md).

## What's inside

<div class="grid cards" markdown>

-   :material-table-cog:{ .lg } **Layouts**

    `row`, `column`, `pax` or `hybrid`, per table, with `plain` or `dict` encodings.
    [Guide](guide/layouts.md)

-   :material-code-braces:{ .lg } **SQL**

    Joins of every kind, correlated subqueries, `GROUP BY`/`HAVING`, set operations, CTEs, views,
    constraints with cascades. Compared with SQLite on 18 million random queries.

-   :material-shield-check:{ .lg } **Transactions**

    `BEGIN`, `COMMIT`, savepoints; one writer with snapshot readers; a write-ahead log checked by
    crashing at every one of its I/O points. [Guide](guide/transactions.md)

-   :material-file-tree:{ .lg } **Indexes**

    B+tree, hash and zone maps, chosen by the optimizer and kept by every change.
    [Guide](guide/indexes.md)

-   :material-script-text:{ .lg } **Scripting**

    Variables, `IF`, `WHILE`, `FOR`, `TRY … CATCH`, functions and procedures stored in the
    database. [Guide](guide/scripting.md)

-   :material-account-lock:{ .lg } **Security**

    Users (SCRAM-SHA-256), roles, `GRANT` and `REVOKE` down to columns, and an encrypted protocol
    (Noise with X25519 and ChaCha20-Poly1305). [Guide](guide/access-control.md)

-   :material-server-network:{ .lg } **Embedded or a server**

    `mapsqld` serves a database to many clients, grouping their commits into one sync.
    [Guide](guide/server.md)

-   :material-translate:{ .lg } **Six languages**

    C, C++, Python, JavaScript (Node, Bun, Deno), Go and Rust, each with a guide and a complete
    program. [Languages](languages/index.md)

</div>

## The project

MapSQL is version 2 of *Custom SQL Journey*, a learning project that became a database people can
use. Version 1 (`bsql`) and its story live on at [the v1 site](../). The
[roadmap](https://github.com/Once-1296/Custom_SQL_Journey/blob/v2.2.0/ROADMAP.md) records every
part and every decision; [Decisions](decisions.md) collects them.
