# MapSQL for Python

[MapSQL](https://once-1296.github.io/Custom_SQL_Journey/latest/) is a SQL database whose physical
storage layout you choose: each table is stored by rows, by columns, or anything in between
(column groups, PAX), described by a small JSON *layout map*, while queries stay plain SQL. It
has ACID transactions over a write-ahead log, B+tree, hash and zone-map indexes, a scripting
language, users and privileges, and an encrypted client–server protocol.

This package is its DB-API 2.0 (PEP 249) driver, with MapSQL itself compiled in: nothing else
to install.

```bash
pip install mapsql
```

```python
from decimal import Decimal
import mapsql

with mapsql.connect("file:shop.db") as db:          # or ":memory:", or mapsql://ada@host/shop
    db.execute("CREATE TABLE items (id BIGINT PRIMARY KEY, name TEXT, price DECIMAL(8, 2))"
               " USING COLUMN")
    db.executemany("INSERT INTO items VALUES (?, ?, ?)",
                   [(1, "lamp", Decimal("19.90")), (2, "desk", Decimal("120.00"))])
    for name, price in db.execute("SELECT name, price FROM items WHERE price < ?", (100,)):
        print(name, price)                           # lamp 19.90
```

- Parameters are `?` (or `:name` with a mapping). Values: `int`, `float`, `str`, `bytes`, `bool`,
  `None`, `Decimal` (exact), `datetime.date`, `time` and `datetime`.
- Autocommit is off, as PEP 249 asks; `with` commits at the end, or rolls back on an exception.
- `executemany` sends its rows as batches: one statement per thousand rows.

Wheels for CPython 3.11 to 3.14 on Linux (x86-64, ARM64), macOS 14+ (Apple silicon, Intel) and
Windows (x64); other platforms build from the sdist with a C++20 compiler.

[The Python guide](https://once-1296.github.io/Custom_SQL_Journey/latest/languages/python/) ·
[SQL reference](https://once-1296.github.io/Custom_SQL_Journey/latest/reference/statements/) ·
[Source](https://github.com/Once-1296/Custom_SQL_Journey) · MIT licence
