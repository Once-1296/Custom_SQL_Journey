# Rust ledger

A bank ledger where money moves but never appears or disappears. A CHECK constraint keeps every
balance at zero or more. Transfers run in batches of 1,000, one transaction per batch and one
savepoint per transfer: a transfer that would overdraw an account fails, is rolled back to its
savepoint, and the batch goes on.

```bash
cargo run --release -- [TRANSFERS] [ACCOUNTS]   # default 20000 1000
```

At the end the program compares the total money with the start's. It uses the published crate,
which compiles MapSQL in; `../run_all.sh` shows how to build it against a checkout instead.
Results: [RESULTS.md](RESULTS.md).
