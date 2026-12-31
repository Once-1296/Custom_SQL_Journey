# Rust

Two crates without dependencies: `mapsql-sys` declares the C API, `mapsql` is safe on top. A
`Statement` borrows its `Connection`, so the compiler rules out using one after its connection is
gone.

```bash
cargo add mapsql
```

The default `bundled` feature compiles MapSQL into your program with the `cc` crate (MSVC, GCC
or Clang). To link a MapSQL you built instead, turn the default features off and set
`MAPSQL_LIB_DIR` to its `lib` folder. Batches: `statement.add_batch(params![...])?` for each row,
then `statement.run_batch()?`.

## A complete program

The shop example: tables, positional and named parameters, exact decimals and dates, a
report, an update, a constraint error, and an integer too big for a double.
It prints exactly [`examples/expected.txt`](https://github.com/Once-1296/Custom_SQL_Journey/blob/v3.0.0/examples/expected.txt),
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
