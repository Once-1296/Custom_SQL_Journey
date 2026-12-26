# C

The C API is modeled on SQLite's: `mapsql_open` a URI, `mapsql_prepare` a statement,
`mapsql_bind_*` its parameters (`?`, `?N` or `:name`, numbered from 1), `mapsql_step` it
(`MAPSQL_ROW` for each row, then `MAPSQL_DONE`), read `mapsql_column_*` (from 0), and
`mapsql_finalize`. Every function returns a code; `mapsql_errmsg(db)` says why.

```bash
cc my_program.c -I$MAPSQL/include -L$MAPSQL/lib -lmapsql -o my_program
```

## A complete program

The shop example: tables, positional and named parameters, exact decimals and dates, a
report, an update, a constraint error, and an integer too big for a double.
It prints exactly [`examples/expected.txt`](https://github.com/Once-1296/Custom_SQL_Journey/blob/v2/part_11/examples/expected.txt),
embedded and against a server, on every build.

```c
--8<-- "examples/c/shop.c"
```

## Transactions

Run `BEGIN`, `COMMIT` and `ROLLBACK` as statements; `mapsql_in_transaction(db)` says whether one
is open (also over the network). The [C API reference](../reference/c-api.md) lists all 41
functions.
