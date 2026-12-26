# Rust

Two crates without dependencies: `mapsql-sys` declares the C API, `mapsql` is safe on top. A
`Statement` borrows its `Connection`, so the compiler rules out using one after its connection is
gone.

```toml
[dependencies]
mapsql = { path = "/path/to/mapsql/bindings/rust/mapsql" }   # and MAPSQL_LIB_DIR=$MAPSQL/lib
```

## A complete program

The shop example: tables, positional and named parameters, exact decimals and dates, a
report, an update, a constraint error, and an integer too big for a double.
It prints exactly [`examples/expected.txt`](https://github.com/Once-1296/Custom_SQL_Journey/blob/v2/part_11/examples/expected.txt),
embedded and against a server, on every build.

```rust
--8<-- "examples/rust/src/main.rs"
```

## Transactions

```rust
let tx = db.transaction()?;          // BEGIN
db.exec("UPDATE accounts SET balance = balance - 10 WHERE id = 1")?;
tx.commit()?;                        // dropping it uncommitted rolls back
```
