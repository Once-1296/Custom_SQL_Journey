# Go orders

An order service under concurrent load, through `database/sql`'s connection pool: one goroutine
places orders (each a transaction of several statements), while four others read reports at the
same time.

```bash
CPATH=$MAPSQL/include LIBRARY_PATH=$MAPSQL/lib go run . [-seconds 5] [-readers 4]
```

MapSQL gives every transaction a snapshot and lets one connection write at a time. So the readers
never wait for the writer, and the program checks that no report ever saw half an order: every
report's sum of order totals equals its sum of order lines. A writer that meets another gets
`Busy`, which `placeOrder` retries. `go.mod` points at the binding in the bundle
(`../../../bindings/go`); change the `replace` line if yours is elsewhere.

Results: [RESULTS.md](RESULTS.md).
