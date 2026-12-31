// An order service under concurrent load: one goroutine places orders, each a transaction, while
// several others read reports at the same time. MapSQL lets one connection write at a time and
// gives every reader a snapshot, so readers never wait for the writer and never see half an
// order; a writer that meets another one gets Busy and retries.
//
//	go run . [-seconds 5] [-readers 4] [-file orders.db]
//
// database/sql keeps a pool of connections; each is a connection of its own to the same file.
package main

import (
	"database/sql"
	"errors"
	"flag"
	"fmt"
	"math/rand"
	"os"
	"sync"
	"sync/atomic"
	"time"

	mapsql "github.com/Once-1296/Custom_SQL_Journey/bindings/go/v3"
)

func must(err error) {
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}

// busy reports whether err is MapSQL's Busy: another connection was writing.
func busy(err error) bool {
	var e *mapsql.Error
	return errors.As(err, &e) && e.CodeName == "Busy"
}

// placeOrder records an order and its lines in one transaction, retrying while another
// connection writes.
func placeOrder(db *sql.DB, id int64, rng *rand.Rand) (retries int) {
	for {
		tx, err := db.Begin()
		must(err)
		_, err = tx.Exec("INSERT INTO orders VALUES (?, ?, 0)", id, rng.Int63n(1000))
		lines := 1 + rng.Intn(4)
		var total int64
		for i := 0; i < lines && err == nil; i++ {
			amount := 100 + rng.Int63n(9900)
			total += amount
			_, err = tx.Exec("INSERT INTO lines VALUES (?, ?, ?)", id, rng.Int63n(500), amount)
		}
		if err == nil {
			_, err = tx.Exec("UPDATE orders SET total = ? WHERE id = ?", total, id)
		}
		if err == nil {
			err = tx.Commit()
		} else {
			tx.Rollback()
		}
		if err == nil {
			return retries
		}
		if !busy(err) {
			must(err)
		}
		retries++
		time.Sleep(time.Millisecond)
	}
}

func main() {
	seconds := flag.Float64("seconds", 5, "how long to run")
	readers := flag.Int("readers", 4, "goroutines reading reports")
	file := flag.String("file", "orders.db", "the database file")
	flag.Parse()
	os.Remove(*file)
	os.Remove(*file + "-wal")
	db, err := sql.Open("mapsql", "file:"+*file)
	must(err)
	defer db.Close()
	db.SetMaxOpenConns(*readers + 2)
	_, err = db.Exec("CREATE TABLE orders (id BIGINT PRIMARY KEY, customer BIGINT NOT NULL, total BIGINT NOT NULL);" +
		"CREATE TABLE lines (order_id BIGINT NOT NULL, product BIGINT NOT NULL, amount BIGINT NOT NULL) USING COLUMN;" +
		"CREATE INDEX lines_order ON lines (order_id)")
	must(err)

	deadline := time.Now().Add(time.Duration(*seconds * float64(time.Second)))
	var orders, retries, reports, torn atomic.Int64
	var wg sync.WaitGroup
	wg.Add(1)
	go func() { // the writer
		defer wg.Done()
		rng := rand.New(rand.NewSource(1226))
		for id := int64(0); time.Now().Before(deadline); id++ {
			retries.Add(int64(placeOrder(db, id, rng)))
			orders.Add(1)
		}
	}()
	for r := 0; r < *readers; r++ {
		wg.Add(1)
		go func() { // a reader: the report, and a check that it never sees half an order
			defer wg.Done()
			for time.Now().Before(deadline) {
				tx, err := db.Begin()
				must(err)
				var placed, sum, lineSum sql.NullInt64
				must(tx.QueryRow("SELECT count(*), sum(total) FROM orders").Scan(&placed, &sum))
				must(tx.QueryRow("SELECT sum(amount) FROM lines").Scan(&lineSum))
				must(tx.Rollback())
				if sum.Int64 != lineSum.Int64 {
					torn.Add(1)
				}
				reports.Add(1)
			}
		}()
	}
	wg.Wait()
	var count, sum, lineSum int64
	must(db.QueryRow("SELECT count(*), sum(total) FROM orders").Scan(&count, &sum))
	must(db.QueryRow("SELECT sum(amount) FROM lines").Scan(&lineSum))
	fmt.Printf("orders placed:       %d (%.0f a second, each a synced transaction; %d retries)\n",
		orders.Load(), float64(orders.Load()) / *seconds, retries.Load())
	fmt.Printf("reports read:        %d (%.0f a second, by %d readers at the same time)\n",
		reports.Load(), float64(reports.Load()) / *seconds, *readers)
	fmt.Printf("reports that saw half an order: %d\n", torn.Load())
	fmt.Printf("totals match the lines: %v (%d orders)\n", sum == lineSum, count)
	os.Remove(*file)
	os.Remove(*file + "-wal")
}
