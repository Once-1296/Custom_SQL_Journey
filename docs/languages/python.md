# Python

A DB-API 2.0 (PEP 249) driver written as a C extension: `paramstyle` is `qmark` (`?`), and
`:name` parameters take a mapping. Values: `int`, `float`, `str`, `bytes`, `bool`, `None`,
`Decimal` (exact), `datetime.date`, `time` and `datetime` (without a time zone).

```bash
pip install mapsql
python3 -c 'import mapsql; print(mapsql.__version__)'
```

The wheels (CPython 3.11 to 3.14 on Linux, macOS 14+ and Windows) have MapSQL compiled in;
elsewhere pip builds it from the sdist with a C++20 compiler. `executemany` sends its rows in
batches of a thousand, each run as one statement.

## A complete program

The shop example: tables, positional and named parameters, exact decimals and dates, a
report, an update, a constraint error, and an integer too big for a double.
It prints exactly [`examples/expected.txt`](https://github.com/Once-1296/Custom_SQL_Journey/blob/v2.2.0/examples/expected.txt),
embedded and against a server, on every build.

```python
--8<-- "examples/python/shop.py"
```

## Transactions

As PEP 249 asks, autocommit is off: the first statement after connecting, `commit()` or
`rollback()` begins a transaction.

```python
db = mapsql.connect("file:shop.db")
db.execute("UPDATE accounts SET balance = balance - 10 WHERE id = 1")
db.execute("UPDATE accounts SET balance = balance + 10 WHERE id = 2")
db.commit()                       # or db.rollback()

with mapsql.connect("file:shop.db") as db:     # commits at the end (rolls back on an exception)
    db.executemany("INSERT INTO log VALUES (?, ?)", rows)

db = mapsql.connect("file:shop.db", autocommit=True)   # each statement commits by itself
```

Errors are PEP 249's classes (`IntegrityError` for a constraint, `ProgrammingError` for bad SQL,
`OperationalError` for `Busy`, ...), each with `code`, `code_name` and `offset`.
