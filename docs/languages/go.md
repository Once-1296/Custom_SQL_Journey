# Go

A `database/sql` driver over cgo, registered as `mapsql`. Parameters are positional (`?`) or
`sql.Named`; `db.Exec` without arguments also runs scripts. DECIMAL comes back as exact text
(`mapsql.Decimal`), DATE and TIMESTAMP as `time.Time` in UTC.

```bash
export CPATH=$MAPSQL/include LIBRARY_PATH=$MAPSQL/lib LD_LIBRARY_PATH=$MAPSQL/lib
# go.mod: replace github.com/Once-1296/Custom_SQL_Journey/bindings/go => $MAPSQL/bindings/go
```

For a server with a password, use `sql.OpenDB(mapsql.NewConnector(uri, password))`. Each pooled
connection to `:memory:` is a database of its own: use `db.SetMaxOpenConns(1)` there.

## A complete program

The shop example: tables, positional and named parameters, exact decimals and dates, a
report, an update, a constraint error, and an integer too big for a double.
It prints exactly [`examples/expected.txt`](https://github.com/Once-1296/Custom_SQL_Journey/blob/v2/part_11/examples/expected.txt),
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
