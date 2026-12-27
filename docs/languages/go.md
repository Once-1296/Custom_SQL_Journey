# Go

A `database/sql` driver over cgo, registered as `mapsql`. Parameters are positional (`?`) or
`sql.Named`; `db.Exec` without arguments also runs scripts. DECIMAL comes back as exact text
(`mapsql.Decimal`), DATE and TIMESTAMP as `time.Time` in UTC.

```bash
go get github.com/Once-1296/Custom_SQL_Journey/bindings/go/v2
```

```go
import mapsql "github.com/Once-1296/Custom_SQL_Journey/bindings/go/v2"
```

cgo compiles MapSQL into your program the first time (about a minute; Go caches it after that),
so a C++20 compiler is all it needs: GCC or Clang, and on Windows MinGW-w64's GCC. To link a
MapSQL you built instead, build with `-tags mapsql_shared` (or `mapsql_static`) and show cgo
the files with `CPATH=$MAPSQL/include LIBRARY_PATH=$MAPSQL/lib`.

Batches: `db.Exec(query, mapsql.Batch{{1, "lamp"}, {2, "desk"}})` runs the statement once per row
as one statement, every row or none.

For a server with a password, use `sql.OpenDB(mapsql.NewConnector(uri, password))`. Each pooled
connection to `:memory:` is a database of its own: use `db.SetMaxOpenConns(1)` there.

## A complete program

The shop example: tables, positional and named parameters, exact decimals and dates, a
report, an update, a constraint error, and an integer too big for a double.
It prints exactly [`examples/expected.txt`](https://github.com/Once-1296/Custom_SQL_Journey/blob/v2.2.0/examples/expected.txt),
embedded and against a server, on every build.

```go
--8<-- "examples/go/shop.go"
```

## Transactions

```go
tx, err := db.BeginTx(ctx, nil)     // serializable; weaker levels are refused
_, err = tx.Exec("UPDATE accounts SET balance = balance - 10 WHERE id = 1")
err = tx.Commit()                   // or tx.Rollback()
```

A write that meets another connection's gets an error whose `CodeName` is `Busy`; retry it. The
[Go orders app](../examples.md) does, under load.
