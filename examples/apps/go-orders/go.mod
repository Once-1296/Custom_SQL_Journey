module example.com/mapsql-orders

go 1.22

// The published module, which compiles MapSQL in (run `go mod tidy` once to fetch it).
// examples/apps/run_all.sh builds against a checkout's bindings/go instead, through a go.work.
require github.com/Once-1296/Custom_SQL_Journey/bindings/go/v2 v2.2.0
