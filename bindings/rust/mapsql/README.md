# mapsql

[MapSQL](https://once-1296.github.io/Custom_SQL_Journey/latest/) is a SQL database whose physical
storage layout you choose: each table is stored by rows, by columns, or anything in between
(column groups, PAX), described by a small JSON *layout map*, while queries stay plain SQL. It
has ACID transactions over a write-ahead log, B+tree, hash and zone-map indexes, a scripting
language, users and privileges, and an encrypted client–server protocol.

This crate is its safe Rust API. MapSQL is compiled into your program (the default `bundled`
feature of [`mapsql-sys`](https://crates.io/crates/mapsql-sys)), so a C++20 compiler is all it
needs: MSVC, GCC or Clang.

```toml
[dependencies]
mapsql = "2.2"
```

```rust
use mapsql::{params, Connection, Value};

let db = Connection::open("file:shop.db")?;        // or ":memory:", or mapsql://ada@host/shop
db.exec("CREATE TABLE items (id BIGINT PRIMARY KEY, name TEXT, price DECIMAL(8, 2)) USING COLUMN")?;
let mut insert = db.prepare("INSERT INTO items VALUES (?, ?, ?)")?;
insert.add_batch(params![1, "lamp", Value::Decimal("19.90".into())])?;
insert.add_batch(params![2, "desk", Value::Decimal("120.00".into())])?;
insert.run_batch()?;                                // both rows in one statement
let mut query = db.prepare("SELECT name, price FROM items WHERE price < ?")?;
for row in query.query(params![100])? {
    let row = row?;
    println!("{} {}", row.get::<String>(0)?, row.get::<String>(1)?);
}
# Ok::<(), mapsql::Error>(())
```

A `Statement` borrows its `Connection`; `db.transaction()` gives a guard that rolls back unless
committed. DECIMAL, DATE, TIME and TIMESTAMP values are their exact text. To link a MapSQL you
built instead, turn off the default features and set `MAPSQL_LIB_DIR` (see `mapsql-sys`).

[The Rust guide](https://once-1296.github.io/Custom_SQL_Journey/latest/languages/rust/) ·
[SQL reference](https://once-1296.github.io/Custom_SQL_Journey/latest/reference/statements/) ·
[Source](https://github.com/Once-1296/Custom_SQL_Journey) · MIT licence
