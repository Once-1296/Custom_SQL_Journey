// The bindings benchmark in Go: MapSQL's database/sql driver against mattn/go-sqlite3.
//
//	bench mapsql|sqlite DB SPEC
//
// SPEC and the output as bench.py's.
package main

import (
	"bufio"
	"database/sql"
	"fmt"
	"os"
	"strconv"
	"strings"
	"time"

	_ "github.com/Once-1296/Custom_SQL_Journey/bindings/go/v3"
	_ "github.com/mattn/go-sqlite3"
)

func must(err error) {
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}

func main() {
	store, path, spec := os.Args[1], os.Args[2], os.Args[3]
	driver := map[string]string{"mapsql": "mapsql", "sqlite": "sqlite3"}[store]
	db, err := sql.Open(driver, path)
	must(err)
	db.SetMaxOpenConns(1) // one connection, as the other languages use
	file, err := os.Open(spec)
	must(err)
	lines := bufio.NewScanner(file)
	lines.Buffer(make([]byte, 1<<20), 1<<20)
	for lines.Scan() {
		fields := strings.SplitN(lines.Text(), "\t", 4)
		name, params, transaction, query := fields[0], fields[1], fields[2], fields[3]
		values := [][]any{{}}
		if params != "-" {
			text, err := os.ReadFile(params)
			must(err)
			values = nil
			for _, v := range strings.Fields(string(text)) {
				n, err := strconv.ParseInt(v, 10, 64)
				must(err)
				values = append(values, []any{n})
			}
		}
		stmt, err := db.Prepare(query)
		must(err)
		best := time.Duration(1 << 62)
		var rows, checksum int64
		for pass := 0; pass < 3; pass++ {
			rows, checksum = 0, 0
			start := time.Now()
			var tx *sql.Tx
			use := stmt
			if transaction == "1" {
				tx, err = db.Begin()
				must(err)
				use = tx.Stmt(stmt)
			}
			for _, value := range values {
				result, err := use.Query(value...)
				must(err)
				columns, err := result.Columns()
				must(err)
				cells := make([]any, len(columns))
				pointers := make([]any, len(columns))
				for i := range cells {
					pointers[i] = &cells[i]
				}
				for result.Next() {
					must(result.Scan(pointers...))
					rows++
					if first, ok := cells[0].(int64); ok {
						checksum += first
					}
				}
				must(result.Err())
				result.Close()
			}
			if tx != nil {
				must(tx.Commit())
			}
			if elapsed := time.Since(start); elapsed < best {
				best = elapsed
			}
		}
		stmt.Close()
		fmt.Printf("%s\t%.6f\t%d\t%d\n", name, best.Seconds(), rows, checksum)
	}
}
