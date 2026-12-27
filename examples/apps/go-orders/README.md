# Go orders

An order service under concurrent load, through `database/sql`'s connection pool: one goroutine
places orders (each a transaction of several statements), while four others read reports at the
same time.

```bash
go mod tidy                          # once: fetches the published driver, which compiles MapSQL in
go run . [-seconds 5] [-readers 4]
```

MapSQL gives every transaction a snapshot and lets one connection write at a time. So the readers
never wait for the writer, and the program checks that no report ever saw half an order: every
report's sum of order totals equals its sum of order lines. A writer that meets another gets
`Busy`, which `placeOrder` retries. To run it against a checkout of MapSQL instead, see
`../run_all.sh` (a `go.work` with the checkout's `bindings/go`).

Results: [RESULTS.md](RESULTS.md).
