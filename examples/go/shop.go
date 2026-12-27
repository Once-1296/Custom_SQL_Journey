// The shop example in Go (examples/README.md): shop URI, with MAPSQL_PASSWORD for a server.
package main

import (
	"database/sql"
	"errors"
	"fmt"
	"log"
	"os"
	"time"

	mapsql "github.com/Once-1296/Custom_SQL_Journey/bindings/go/v2"
)

func main() {
	db := sql.OpenDB(mapsql.NewConnector(os.Args[1], os.Getenv("MAPSQL_PASSWORD")))
	defer db.Close()
	db.SetMaxOpenConns(1) // one connection, so one session (and one :memory: database)

	// 1. The tables.
	must(db.Exec("CREATE TABLE customers (id BIGINT PRIMARY KEY, name TEXT NOT NULL);" +
		"CREATE TABLE orders (id BIGINT PRIMARY KEY," +
		" customer BIGINT NOT NULL REFERENCES customers (id)," +
		" amount DECIMAL(10, 2) NOT NULL, placed DATE NOT NULL, paid BOOLEAN NOT NULL)"))

	// 2. Customers, with positional parameters.
	insertCustomer, err := db.Prepare("INSERT INTO customers VALUES (?, ?)")
	check(err)
	var inserted int64
	for i, name := range []string{"Ada", "Grace", "Linus"} {
		inserted += affected(insertCustomer.Exec(i+1, name))
	}
	fmt.Printf("inserted %d customers\n", inserted)

	// 3. Orders, with named parameters; Decimal and Date carry their exact text.
	insertOrder, err := db.Prepare("INSERT INTO orders VALUES (:id, :customer, :amount, :placed, :paid)")
	check(err)
	inserted = 0
	for _, o := range []struct {
		id, customer int
		amount       mapsql.Decimal
		placed       mapsql.Date
		paid         bool
	}{
		{1, 1, "19.99", "2026-12-01", true},
		{2, 1, "5.01", "2026-12-03", false},
		{3, 2, "120.00", "2026-12-02", true},
	} {
		inserted += affected(insertOrder.Exec(sql.Named("id", o.id), sql.Named("customer", o.customer),
			sql.Named("amount", o.amount), sql.Named("placed", o.placed), sql.Named("paid", o.paid)))
	}
	fmt.Printf("inserted %d orders\n", inserted)

	// 4. Totals.
	rows, err := db.Query("SELECT c.name, count(o.id), sum(o.amount)" +
		" FROM customers c LEFT JOIN orders o ON o.customer = c.id" +
		" GROUP BY c.name ORDER BY c.name")
	check(err)
	for rows.Next() {
		var name string
		var count int64
		var total sql.NullString
		check(rows.Scan(&name, &count, &total))
		if !total.Valid {
			total.String = "NULL"
		}
		fmt.Println(name, count, total.String)
	}
	check(rows.Err())

	// 5. Typed values back: the amount as exact text, the date as a time.Time.
	rows, err = db.Query("SELECT id, amount, placed, paid FROM orders WHERE placed >= ? ORDER BY id",
		mapsql.Date("2026-12-02"))
	check(err)
	for rows.Next() {
		var id int64
		var amount string
		var placed time.Time
		var paid bool
		check(rows.Scan(&id, &amount, &placed, &paid))
		fmt.Printf("order %d %s %s %t\n", id, amount, placed.Format("2006-01-02"), paid)
	}
	check(rows.Err())

	// 6. An update.
	fmt.Printf("marked %d orders paid\n", affected(db.Exec("UPDATE orders SET paid = TRUE WHERE NOT paid")))

	// 7. An error, expected this time.
	_, err = db.Exec("INSERT INTO orders VALUES (4, 99, 1.00, ?, FALSE)", mapsql.Date("2026-12-04"))
	var mapsqlErr *mapsql.Error
	if !errors.As(err, &mapsqlErr) {
		log.Fatalf("expected a MapSQL error, got %v", err)
	}
	fmt.Printf("error %s: %s\n", mapsqlErr.CodeName, mapsqlErr.Message)

	// 8. A big integer: int64 holds it exactly.
	var big int64
	check(db.QueryRow("SELECT 9007199254740993").Scan(&big))
	fmt.Printf("big %d\n", big)
}

func check(err error) {
	if err != nil {
		log.Fatal(err)
	}
}

func must(_ sql.Result, err error) { check(err) }

func affected(result sql.Result, err error) int64 {
	check(err)
	n, err := result.RowsAffected()
	check(err)
	return n
}
