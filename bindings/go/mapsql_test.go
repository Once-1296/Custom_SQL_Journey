package mapsql_test

// The Go driver: database/sql through it, and how values cross between Go and MapSQL.

import (
	"bytes"
	"context"
	"database/sql"
	"errors"
	"path/filepath"
	"reflect"
	"testing"
	"time"

	mapsql "github.com/Once-1296/Custom_SQL_Journey/bindings/go/v2"
)

// shop opens a database in memory, on one connection: each pooled connection to :memory: would
// be a database of its own.
func shop(t *testing.T) *sql.DB {
	t.Helper()
	db, err := sql.Open("mapsql", ":memory:")
	if err != nil {
		t.Fatal(err)
	}
	db.SetMaxOpenConns(1)
	t.Cleanup(func() { db.Close() })
	mustExec(t, db, "CREATE TABLE items (id BIGINT PRIMARY KEY, name TEXT NOT NULL, price DECIMAL(8, 2));"+
		"INSERT INTO items VALUES (1, 'lamp', 19.90), (2, 'desk', 120.00)")
	return db
}

func mustExec(t *testing.T, db *sql.DB, query string, args ...any) sql.Result {
	t.Helper()
	result, err := db.Exec(query, args...)
	if err != nil {
		t.Fatalf("%s: %v", query, err)
	}
	return result
}

func TestQueryingRows(t *testing.T) {
	db := shop(t)
	rows, err := db.Query("SELECT id, name FROM items ORDER BY id")
	if err != nil {
		t.Fatal(err)
	}
	defer rows.Close()
	// (Before reading: the rows close themselves after the last one.)
	columns, err := rows.ColumnTypes()
	if err != nil || len(columns) != 2 || columns[1].DatabaseTypeName() != "TEXT" {
		t.Errorf("column types: %v, %v", columns, err)
	}
	var got []string
	for rows.Next() {
		var id int64
		var name string
		if err := rows.Scan(&id, &name); err != nil {
			t.Fatal(err)
		}
		got = append(got, name)
	}
	if want := []string{"lamp", "desk"}; !reflect.DeepEqual(got, want) {
		t.Errorf("got %v, want %v", got, want)
	}
}

func TestValuesRoundTrip(t *testing.T) {
	cases := []struct {
		sqlType string
		in      any
		want    any
	}{
		{"BOOLEAN", true, true},
		{"BIGINT", int64(9007199254740993), int64(9007199254740993)},
		{"INTEGER", 42, int64(42)},
		{"DOUBLE", 0.1, 0.1},
		{"TEXT", "Zoë 🐘", "Zoë 🐘"},
		{"BLOB", []byte{0, 255}, []byte{0, 255}},
		{"DECIMAL(10, 2)", mapsql.Decimal("12.30"), "12.30"},
		{"DATE", mapsql.Date("2026-12-24"), time.Date(2026, 12, 24, 0, 0, 0, 0, time.UTC)},
		{"TIME", mapsql.Time("07:05:00.5"), "07:05:00.5"},
		{"TIMESTAMP", time.Date(2026, 12, 24, 18, 30, 0, 250000000, time.UTC),
			time.Date(2026, 12, 24, 18, 30, 0, 250000000, time.UTC)},
		{"TEXT", nil, nil},
	}
	for _, c := range cases {
		t.Run(c.sqlType, func(t *testing.T) {
			db := shop(t)
			mustExec(t, db, "CREATE TABLE t (v "+c.sqlType+")")
			mustExec(t, db, "INSERT INTO t VALUES (?)", c.in)
			var got any
			if err := db.QueryRow("SELECT v FROM t").Scan(&got); err != nil {
				t.Fatal(err)
			}
			if b, ok := got.([]byte); ok && c.want != nil {
				if !bytes.Equal(b, c.want.([]byte)) {
					t.Errorf("got %v, want %v", got, c.want)
				}
				return
			}
			if !reflect.DeepEqual(got, c.want) {
				t.Errorf("got %#v, want %#v", got, c.want)
			}
		})
	}
}

func TestATimeStampIsStoredInUTC(t *testing.T) {
	db := shop(t)
	zone := time.FixedZone("UTC+2", 2*60*60)
	var text string
	err := db.QueryRow("SELECT CAST(? AS TEXT)", time.Date(2026, 12, 24, 20, 0, 0, 0, zone)).Scan(&text)
	if err != nil || text != "2026-12-24 18:00:00" {
		t.Errorf("got %q, %v", text, err)
	}
}

func TestDecimalsStayExact(t *testing.T) {
	var total string
	if err := shop(t).QueryRow("SELECT sum(price) * 3 FROM items").Scan(&total); err != nil {
		t.Fatal(err)
	}
	if total != "419.70" {
		t.Errorf("got %s", total)
	}
}

func TestNamedParameters(t *testing.T) {
	db := shop(t)
	var name string
	err := db.QueryRow("SELECT name FROM items WHERE id = :id", sql.Named("id", 2)).Scan(&name)
	if err != nil || name != "desk" {
		t.Errorf("got %q, %v", name, err)
	}
	err = db.QueryRow("SELECT name FROM items WHERE id = :id", sql.Named("nope", 2)).Scan(&name)
	if err == nil || err.Error() != "the statement has no parameter :nope" {
		t.Errorf("got %v", err)
	}
}

func TestRowsAffected(t *testing.T) {
	db := shop(t)
	for _, c := range []struct {
		query string
		want  int64
	}{
		{"UPDATE items SET price = price + 1", 2},
		{"DELETE FROM items WHERE id = 99", 0},
		{"CREATE TABLE other (a BIGINT)", 0},
		{"INSERT INTO other VALUES (1), (2), (3)", 3},
	} {
		affected, err := mustExec(t, db, c.query).RowsAffected()
		if err != nil || affected != c.want {
			t.Errorf("%s: got %d, %v; want %d", c.query, affected, err, c.want)
		}
	}
	if _, err := mustExec(t, db, "DELETE FROM other").LastInsertId(); err == nil {
		t.Error("LastInsertId should be an error")
	}
}

func TestErrorsCarryCodeNameAndOffset(t *testing.T) {
	db := shop(t)
	_, err := db.Query("SELECT nope FROM items")
	var mapsqlErr *mapsql.Error
	if !errors.As(err, &mapsqlErr) {
		t.Fatalf("got %v", err)
	}
	if mapsqlErr.CodeName != "NotFound" || mapsqlErr.Offset != 7 || mapsqlErr.Message != "there is no column nope" {
		t.Errorf("got %+v", mapsqlErr)
	}
	_, err = db.Exec("INSERT INTO items VALUES (1, 'again', 1)")
	if !errors.As(err, &mapsqlErr) || mapsqlErr.CodeName != "ConstraintViolation" {
		t.Errorf("got %v", err)
	}
	if _, err := db.Exec("SELECT ?, ?", 1); err == nil {
		t.Error("too few values should be an error")
	}
}

func count(t *testing.T, db interface {
	QueryRow(string, ...any) *sql.Row
}) int64 {
	t.Helper()
	var n int64
	if err := db.QueryRow("SELECT count(*) FROM items").Scan(&n); err != nil {
		t.Fatal(err)
	}
	return n
}

func TestTransactionsCommitOrRollBack(t *testing.T) {
	db := shop(t)
	tx, err := db.Begin()
	if err != nil {
		t.Fatal(err)
	}
	if _, err := tx.Exec("DELETE FROM items"); err != nil {
		t.Fatal(err)
	}
	if n := count(t, tx); n != 0 {
		t.Errorf("the transaction sees its own delete: got %d", n)
	}
	if err := tx.Rollback(); err != nil {
		t.Fatal(err)
	}
	if n := count(t, db); n != 2 {
		t.Errorf("after the rollback: got %d rows", n)
	}
	tx, _ = db.Begin()
	tx.Exec("INSERT INTO items VALUES (3, 'chair', 5)")
	if err := tx.Commit(); err != nil {
		t.Fatal(err)
	}
	if n := count(t, db); n != 3 {
		t.Errorf("after the commit: got %d rows", n)
	}
}

func TestOnlySerializableTransactionsAreOffered(t *testing.T) {
	db := shop(t)
	_, err := db.BeginTx(context.Background(), &sql.TxOptions{Isolation: sql.LevelReadCommitted})
	var mapsqlErr *mapsql.Error
	if !errors.As(err, &mapsqlErr) || mapsqlErr.CodeName != "NotSupported" {
		t.Errorf("got %v", err)
	}
	tx, err := db.BeginTx(context.Background(), &sql.TxOptions{Isolation: sql.LevelSerializable})
	if err != nil {
		t.Fatal(err)
	}
	tx.Rollback()
}

// names reads the items' names in id order.
func names(t *testing.T, db interface {
	Query(string, ...any) (*sql.Rows, error)
}) []string {
	t.Helper()
	rows, err := db.Query("SELECT name FROM items ORDER BY id")
	if err != nil {
		t.Fatal(err)
	}
	defer rows.Close()
	var got []string
	for rows.Next() {
		var name string
		rows.Scan(&name)
		got = append(got, name)
	}
	return got
}

func TestABatchInsertsEveryRowInOneExec(t *testing.T) {
	db := shop(t)
	result := mustExec(t, db, "INSERT INTO items VALUES (?, ?, ?)",
		mapsql.Batch{{3, "chair", mapsql.Decimal("45.00")}, {4, "shelf", 80}, {5, "rug", nil}})
	if n, _ := result.RowsAffected(); n != 3 {
		t.Errorf("rows affected: got %d, want 3", n)
	}
	if got, want := names(t, db), []string{"lamp", "desk", "chair", "shelf", "rug"}; !reflect.DeepEqual(got, want) {
		t.Errorf("got %v, want %v", got, want)
	}
}

func TestABatchWithAFailingRowChangesNothing(t *testing.T) {
	db := shop(t)
	_, err := db.Exec("INSERT INTO items VALUES (?, ?, ?)",
		mapsql.Batch{{3, "chair", 45}, {1, "a second lamp", 10}, {4, "shelf", 80}})
	var mapsqlErr *mapsql.Error
	if !errors.As(err, &mapsqlErr) || mapsqlErr.CodeName != "ConstraintViolation" {
		t.Fatalf("got %v", err)
	}
	if n := count(t, db); n != 2 {
		t.Errorf("got %d rows, want the 2 from before", n)
	}
}

func TestABatchRunsOnATransactionAndAPreparedStatement(t *testing.T) {
	db := shop(t)
	tx, _ := db.Begin()
	insert, err := tx.Prepare("INSERT INTO items VALUES (:id, :name, 1)")
	if err != nil {
		t.Fatal(err)
	}
	_, err = insert.Exec(mapsql.Batch{
		{sql.Named("id", 3), sql.Named("name", "chair")},
		{sql.Named("name", "shelf"), sql.Named("id", 4)},
	})
	if err != nil {
		t.Fatal(err)
	}
	if n := count(t, tx); n != 4 {
		t.Errorf("inside the transaction: got %d rows, want 4", n)
	}
	tx.Rollback()
	if n := count(t, db); n != 2 {
		t.Errorf("after the rollback: got %d rows, want 2", n)
	}
}

func TestARowThatCantBeBoundLeavesNothingInTheBatch(t *testing.T) {
	db := shop(t)
	insert, err := db.Prepare("INSERT INTO items VALUES (?, ?, 1)")
	if err != nil {
		t.Fatal(err)
	}
	defer insert.Close()
	if _, err := insert.Exec(mapsql.Batch{{3, "chair"}, {4, struct{}{}}}); err == nil {
		t.Fatal("a struct should be refused")
	}
	if _, err := insert.Exec(mapsql.Batch{{5, "rug"}, {6}}); err == nil {
		t.Fatal("a row with too few values should be refused")
	}
	if _, err := insert.Exec(mapsql.Batch{{7, "stool"}}); err != nil {
		t.Fatal(err)
	}
	if got, want := names(t, db), []string{"lamp", "desk", "stool"}; !reflect.DeepEqual(got, want) {
		t.Errorf("got %v, want %v: rows from the failed batches came back", got, want)
	}
}

func TestABatchMustBeExecsOnlyArgument(t *testing.T) {
	db := shop(t)
	if _, err := db.Exec("INSERT INTO items VALUES (?, ?, 1)", 3, mapsql.Batch{{"chair"}}); err == nil {
		t.Error("a Batch beside other values should be an error")
	}
	if _, err := db.Query("SELECT ?", mapsql.Batch{{1}}); err == nil {
		t.Error("a Batch in a query should be an error")
	}
	result := mustExec(t, db, "INSERT INTO items VALUES (?, ?, 1)", mapsql.Batch{})
	if n, _ := result.RowsAffected(); n != 0 {
		t.Errorf("an empty batch: got %d rows affected", n)
	}
}

func TestDataSurvivesReopening(t *testing.T) {
	path := filepath.Join(t.TempDir(), "shop.db")
	db, _ := sql.Open("mapsql", "file:"+path)
	mustExec(t, db, "CREATE TABLE kept (a BIGINT); INSERT INTO kept VALUES (7)")
	db.Close()
	db, _ = sql.Open("mapsql", "file:"+path)
	defer db.Close()
	var a int64
	if err := db.QueryRow("SELECT a FROM kept").Scan(&a); err != nil || a != 7 {
		t.Errorf("got %d, %v", a, err)
	}
}

// The C API takes lengths as int, so a longer value is refused rather than cut. The slice is
// never written, so its zeroed pages cost address space only.
func TestAValueOver2GiBIsRefused(t *testing.T) {
	db := shop(t)
	_, err := db.Exec("SELECT ?", make([]byte, 1<<31))
	var mapsqlErr *mapsql.Error
	if !errors.As(err, &mapsqlErr) || mapsqlErr.CodeName != "DataError" ||
		mapsqlErr.Message != "a value longer than 2147483647 bytes can't be bound" {
		t.Fatalf("got %v", err)
	}
}
