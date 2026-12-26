# Rust ledger

A bank ledger where money moves but never appears or disappears. A CHECK constraint keeps every
balance at zero or more. Transfers run in batches of 1,000, one transaction per batch and one
savepoint per transfer: a transfer that would overdraw an account fails, is rolled back to its
savepoint, and the batch goes on.

```bash
MAPSQL_LIB_DIR=$MAPSQL/lib cargo run --release -- [TRANSFERS] [ACCOUNTS]   # default 20000 1000
```

At the end the program compares the total money with the start's. `Cargo.toml` points at the
binding in the bundle (`../../../bindings/rust/mapsql`). Results: [RESULTS.md](RESULTS.md).
