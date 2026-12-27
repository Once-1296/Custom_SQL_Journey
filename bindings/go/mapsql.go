// Package mapsql is MapSQL's driver for database/sql, over the C API (mapsql.h) through cgo.
//
//	db, err := sql.Open("mapsql", "file:shop.db")
//	db.Exec("CREATE TABLE items (id BIGINT PRIMARY KEY, price DECIMAL(8, 2))")
//	db.Exec("INSERT INTO items VALUES (?, ?)", 1, mapsql.Decimal("19.90"))
//
// The data source name is a MapSQL URI: file:PATH, PATH, :memory: or mapsql://USER@HOST[:PORT].
// For a server with a password, use sql.OpenDB(mapsql.NewConnector(uri, password)).
//
// MapSQL itself is compiled into the program from its amalgamation (mapsql_amalgamation.cpp), so
// `go get` is all it takes, given a C++20 compiler for cgo (on Windows, MinGW-w64's GCC). The
// build tags mapsql_shared and mapsql_static link a build of MapSQL instead: its shared library
// (libmapsql), or its static one (libmapsql_core) and the C++ standard library. Show the
// compiler mapsql.h and the library, for example with CPATH=<repo>/include and
// LIBRARY_PATH=<build>/src (which, unlike CGO_CFLAGS, allow spaces in paths). See
// docs/reference/bindings.md.
package mapsql

/*
#cgo CXXFLAGS: -std=c++20 -O2 -fexceptions -w
#cgo mapsql_shared LDFLAGS: -lmapsql
#cgo mapsql_static,linux LDFLAGS: -lmapsql_core -lstdc++ -lm -lpthread
#cgo mapsql_static,darwin LDFLAGS: -lmapsql_core -lc++
#cgo !mapsql_shared,!mapsql_static,linux LDFLAGS: -lm -lpthread
#cgo windows LDFLAGS: -lbcrypt -lws2_32
#cgo !mapsql_shared,!mapsql_static,windows LDFLAGS: -static-libgcc -static-libstdc++ -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic
#include <stdlib.h>
#include "mapsql.h"
*/
import "C"

import (
	"context"
	"database/sql"
	"database/sql/driver"
	"errors"
	"fmt"
	"io"
	"strings"
	"time"
	"unsafe"
)

func init() {
	sql.Register("mapsql", &Driver{})
}

// Version is MapSQL's version.
func Version() string { return C.GoString(C.mapsql_version()) }

// Error is every error MapSQL reports.
type Error struct {
	Code     int    // the C API's result code
	CodeName string // its name: "ConstraintViolation", "SyntaxError", ...
	Message  string
	Offset   int // the byte offset in the statement the error is about, or -1
}

func (e *Error) Error() string { return e.Message }

func errorFrom(db *C.mapsql_db, code C.int) error {
	return &Error{
		Code:     int(code),
		CodeName: C.GoString(C.mapsql_errstr(code)),
		Message:  C.GoString(C.mapsql_errmsg(db)),
		Offset:   int(C.mapsql_error_offset(db)),
	}
}

func misuse(message string) error {
	return &Error{Code: C.MAPSQL_INVALID_ARGUMENT, CodeName: "InvalidArgument", Message: message, Offset: -1}
}

// Decimal is an exact DECIMAL as its text, "19.99": Go has no standard decimal type, so DECIMAL
// values come back as strings and go in as Decimal.
type Decimal string

// Date is a DATE as its text, "2026-12-24". (A time.Time binds as a TIMESTAMP.)
type Date string

// Time is a TIME as its text, "07:05:00"; TIME values come back as strings.
type Time string

// Batch is many rows for one statement, passed to Exec as its only argument:
//
//	db.Exec("INSERT INTO items VALUES (?, ?)", mapsql.Batch{{1, "lamp"}, {2, "desk"}})
//
// The statement runs once for each row, in order, as one statement: every row, or if one fails
// none of them. An INSERT ... VALUES (?, ...) takes the whole batch in one run, much faster than
// an Exec per row. A row holds values as Exec takes them (sql.Named ones for :name parameters);
// RowsAffected is the rows changed in all. It works on a DB, a Conn, a Tx and a prepared Stmt.
type Batch [][]any

// ----- The driver --------------------------------------------------------------------------

// Driver is the database/sql driver, registered as "mapsql".
type Driver struct{}

// Open opens a connection to `uri`, without a password.
func (d *Driver) Open(uri string) (driver.Conn, error) { return open(uri, "") }

// OpenConnector lets sql.Open share the URI among the pool's connections.
func (d *Driver) OpenConnector(uri string) (driver.Connector, error) {
	return &Connector{uri: uri}, nil
}

// Connector opens connections with a password, for sql.OpenDB.
type Connector struct {
	uri, password string
}

// NewConnector is for a mapsql:// URI with a password: sql.OpenDB(mapsql.NewConnector(uri, pw)).
func NewConnector(uri, password string) *Connector {
	return &Connector{uri: uri, password: password}
}

func (c *Connector) Connect(ctx context.Context) (driver.Conn, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	return open(c.uri, c.password)
}

func (c *Connector) Driver() driver.Driver { return &Driver{} }

func open(uri, password string) (*conn, error) {
	curi := C.CString(uri)
	defer C.free(unsafe.Pointer(curi))
	var cpassword *C.char
	if password != "" {
		cpassword = C.CString(password)
		defer C.free(unsafe.Pointer(cpassword))
	}
	var db *C.mapsql_db
	if code := C.mapsql_open(curi, cpassword, &db); code != C.MAPSQL_OK {
		err := errorFrom(db, code)
		C.mapsql_close(db)
		return nil, err
	}
	return &conn{db: db}, nil
}

// ----- Connections -------------------------------------------------------------------------

// conn is one connection. database/sql uses a connection from one goroutine at a time.
type conn struct {
	db *C.mapsql_db // nil once closed
}

func (c *conn) Prepare(query string) (driver.Stmt, error) {
	return c.PrepareContext(context.Background(), query)
}

func (c *conn) PrepareContext(ctx context.Context, query string) (driver.Stmt, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	if c.db == nil {
		return nil, driver.ErrBadConn
	}
	cquery := C.CString(query)
	defer C.free(unsafe.Pointer(cquery))
	var handle *C.mapsql_stmt
	if code := C.mapsql_prepare(c.db, cquery, &handle); code != C.MAPSQL_OK {
		return nil, errorFrom(c.db, code)
	}
	return &stmt{conn: c, handle: handle}, nil
}

func (c *conn) Close() error {
	C.mapsql_close(c.db)
	c.db = nil
	return nil
}

// Begin starts a transaction (BEGIN), which the Tx's Commit or Rollback ends.
func (c *conn) Begin() (driver.Tx, error) {
	return c.BeginTx(context.Background(), driver.TxOptions{})
}

// BeginTx starts a transaction. MapSQL's transactions are serializable (one writer at a time,
// readers on snapshots), so the default, serializable and snapshot levels are what it gives;
// weaker levels would be a promise it can't keep, and read-only transactions aren't separate.
func (c *conn) BeginTx(ctx context.Context, opts driver.TxOptions) (driver.Tx, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	switch sql.IsolationLevel(opts.Isolation) {
	case sql.LevelDefault, sql.LevelSerializable, sql.LevelSnapshot:
	default:
		return nil, &Error{Code: C.MAPSQL_NOT_SUPPORTED, CodeName: "NotSupported",
			Message: "MapSQL's transactions are serializable; " +
				sql.IsolationLevel(opts.Isolation).String() + " isn't offered", Offset: -1}
	}
	if opts.ReadOnly {
		return nil, &Error{Code: C.MAPSQL_NOT_SUPPORTED, CodeName: "NotSupported",
			Message: "read-only transactions aren't offered; a transaction that only reads never blocks a writer anyway", Offset: -1}
	}
	if err := c.script("BEGIN"); err != nil {
		return nil, err
	}
	return &tx{conn: c}, nil
}

// script runs a script on the connection.
func (c *conn) script(query string) error {
	if c.db == nil {
		return driver.ErrBadConn
	}
	cquery := C.CString(query)
	defer C.free(unsafe.Pointer(cquery))
	if code := C.mapsql_exec(c.db, cquery); code != C.MAPSQL_OK {
		return errorFrom(c.db, code)
	}
	return nil
}

// tx is a transaction in progress on one connection.
type tx struct{ conn *conn }

func (t *tx) Commit() error   { return t.conn.script("COMMIT") }
func (t *tx) Rollback() error { return t.conn.script("ROLLBACK") }

// ExecContext without arguments also runs scripts, several statements in one text (which can't
// be prepared), as db.Exec does in most drivers; a script reports 0 rows affected.
func (c *conn) ExecContext(ctx context.Context, query string, args []driver.NamedValue) (driver.Result, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	if c.db == nil {
		return nil, driver.ErrBadConn
	}
	prepared, err := c.PrepareContext(ctx, query)
	if err == nil {
		defer prepared.Close()
		return prepared.(*stmt).ExecContext(ctx, args)
	}
	var mapsqlErr *Error
	if len(args) > 0 || !errors.As(err, &mapsqlErr) || mapsqlErr.Code != C.MAPSQL_INVALID_ARGUMENT {
		return nil, err
	}
	cquery := C.CString(query)
	defer C.free(unsafe.Pointer(cquery))
	if code := C.mapsql_exec(c.db, cquery); code != C.MAPSQL_OK {
		return nil, errorFrom(c.db, code)
	}
	return result(-1), nil
}

// CheckNamedValue lets Decimal, Date and Time through as themselves, and every integer type.
func (c *conn) CheckNamedValue(value *driver.NamedValue) error {
	switch v := value.Value.(type) {
	case Decimal, Date, Time, nil, bool, int64, float64, string, []byte, time.Time, Batch:
		return nil
	case int:
		value.Value = int64(v)
	case int8:
		value.Value = int64(v)
	case int16:
		value.Value = int64(v)
	case int32:
		value.Value = int64(v)
	case uint8:
		value.Value = int64(v)
	case uint16:
		value.Value = int64(v)
	case uint32:
		value.Value = int64(v)
	case uint:
		if uint64(v) > 1<<63-1 {
			return misuse(fmt.Sprintf("%d doesn't fit a BIGINT", v))
		}
		value.Value = int64(v)
	case uint64:
		if v > 1<<63-1 {
			return misuse(fmt.Sprintf("%d doesn't fit a BIGINT", v))
		}
		value.Value = int64(v)
	case float32:
		value.Value = float64(v)
	default:
		return driver.ErrSkip // the default conversions (driver.Valuer and friends)
	}
	return nil
}

// ----- Statements --------------------------------------------------------------------------

type stmt struct {
	conn   *conn
	handle *C.mapsql_stmt
}

func (s *stmt) Close() error {
	C.mapsql_finalize(s.handle) // safe even after the connection closed
	s.handle = nil
	return nil
}

// NumInput is -1, so database/sql leaves counting to bind (named arguments make its count
// misleading).
func (s *stmt) NumInput() int { return -1 }

func (s *stmt) bind(args []driver.NamedValue) error {
	if s.handle == nil || s.conn.db == nil {
		return driver.ErrBadConn
	}
	C.mapsql_reset(s.handle)
	return s.bindValues(args)
}

// bindValues is bind without the reset, which would drop a batch being built.
func (s *stmt) bindValues(args []driver.NamedValue) error {
	for _, arg := range args {
		if _, ok := arg.Value.(Batch); ok {
			return misuse("a Batch must be the only argument, to Exec")
		}
	}
	C.mapsql_clear_bindings(s.handle)
	count := int(C.mapsql_bind_parameter_count(s.handle))
	if len(args) != count {
		return misuse(fmt.Sprintf("the statement has %d parameters, but %d values were given", count, len(args)))
	}
	for _, arg := range args {
		index := arg.Ordinal
		if arg.Name != "" {
			name := C.CString(":" + arg.Name)
			index = int(C.mapsql_bind_parameter_index(s.handle, name))
			C.free(unsafe.Pointer(name))
			if index == 0 {
				return misuse("the statement has no parameter :" + arg.Name)
			}
		}
		if err := s.bindOne(C.int(index), arg.Value); err != nil {
			return err
		}
	}
	return nil
}

// maxBindLength is the C API's limit: it takes lengths as int.
const maxBindLength = 1<<31 - 1

// errTooLong refuses a value the C API's int length can't hold, rather than cutting it.
var errTooLong = &Error{Code: C.MAPSQL_DATA_ERROR, CodeName: "DataError",
	Message: "a value longer than 2147483647 bytes can't be bound", Offset: -1}

func (s *stmt) bindText(index C.int, kind C.int, text string) C.int {
	ctext := C.CString(text)
	defer C.free(unsafe.Pointer(ctext))
	return C.mapsql_bind_typed(s.handle, index, kind, ctext, C.int(len(text)))
}

// bindLength is the length of a value to bind, or errTooLong.
func bindLength(value driver.Value) error {
	length := 0
	switch v := value.(type) {
	case string:
		length = len(v)
	case []byte:
		length = len(v)
	case Decimal:
		length = len(v)
	case Date:
		length = len(v)
	case Time:
		length = len(v)
	}
	if length > maxBindLength {
		return errTooLong
	}
	return nil
}

func (s *stmt) bindOne(index C.int, value driver.Value) error {
	if err := bindLength(value); err != nil {
		return err
	}
	var code C.int
	switch v := value.(type) {
	case nil:
		code = C.mapsql_bind_null(s.handle, index)
	case bool:
		flag := C.int(0)
		if v {
			flag = 1
		}
		code = C.mapsql_bind_bool(s.handle, index, flag)
	case int64:
		code = C.mapsql_bind_int64(s.handle, index, C.int64_t(v))
	case float64:
		code = C.mapsql_bind_double(s.handle, index, C.double(v))
	case string:
		text := C.CString(v)
		code = C.mapsql_bind_text(s.handle, index, text, C.int(len(v)))
		C.free(unsafe.Pointer(text))
	case []byte:
		var data unsafe.Pointer
		if len(v) > 0 {
			data = C.CBytes(v)
			defer C.free(data)
		}
		code = C.mapsql_bind_blob(s.handle, index, data, C.int(len(v)))
	case Decimal:
		code = s.bindText(index, C.MAPSQL_TYPE_DECIMAL, string(v))
	case Date:
		code = s.bindText(index, C.MAPSQL_TYPE_DATE, string(v))
	case Time:
		code = s.bindText(index, C.MAPSQL_TYPE_TIME, string(v))
	case time.Time:
		// An instant: stored as a TIMESTAMP in UTC.
		code = s.bindText(index, C.MAPSQL_TYPE_TIMESTAMP, v.UTC().Format("2006-01-02 15:04:05.999999"))
	default:
		return misuse(fmt.Sprintf("can't bind a value of type %T to parameter %d", value, index))
	}
	if code != C.MAPSQL_OK {
		return errorFrom(s.conn.db, code)
	}
	return nil
}

// run binds and takes the first step, which runs the statement.
func (s *stmt) run(ctx context.Context, args []driver.NamedValue) (C.int, error) {
	if err := ctx.Err(); err != nil {
		return 0, err
	}
	if err := s.bind(args); err != nil {
		return 0, err
	}
	code := C.mapsql_step(s.handle)
	if code != C.MAPSQL_ROW && code != C.MAPSQL_DONE {
		return 0, errorFrom(s.conn.db, code)
	}
	return code, nil
}

func (s *stmt) ExecContext(ctx context.Context, args []driver.NamedValue) (driver.Result, error) {
	if len(args) == 1 {
		if batch, ok := args[0].Value.(Batch); ok {
			return s.execBatch(ctx, batch)
		}
	}
	if _, err := s.run(ctx, args); err != nil {
		return nil, err
	}
	return result(C.mapsql_stmt_changes(s.handle)), nil
}

// execBatch adds each row to the statement's batch (mapsql_add_batch) and runs them all.
func (s *stmt) execBatch(ctx context.Context, batch Batch) (driver.Result, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	if s.handle == nil || s.conn.db == nil {
		return nil, driver.ErrBadConn
	}
	C.mapsql_reset(s.handle) // and again on an error, which drops the rows added so far
	for _, row := range batch {
		args, err := s.conn.batchRow(row)
		if err == nil {
			err = s.bindValues(args)
		}
		if err == nil {
			if code := C.mapsql_add_batch(s.handle); code != C.MAPSQL_OK {
				err = errorFrom(s.conn.db, code)
			}
		}
		if err != nil {
			C.mapsql_reset(s.handle)
			return nil, err
		}
	}
	if code := C.mapsql_run_batch(s.handle); code != C.MAPSQL_DONE {
		return nil, errorFrom(s.conn.db, code)
	}
	return result(C.mapsql_stmt_changes(s.handle)), nil
}

// batchRow converts a batch's row as database/sql converts Exec's arguments.
func (c *conn) batchRow(row []any) ([]driver.NamedValue, error) {
	args := make([]driver.NamedValue, len(row))
	for i, value := range row {
		arg := driver.NamedValue{Ordinal: i + 1, Value: value}
		if named, ok := value.(sql.NamedArg); ok {
			arg.Name, arg.Value = named.Name, named.Value
		}
		switch err := c.CheckNamedValue(&arg); err {
		case nil:
		case driver.ErrSkip:
			converted, err := driver.DefaultParameterConverter.ConvertValue(arg.Value)
			if err != nil {
				return nil, fmt.Errorf("mapsql: converting a batch's value %d: %w", i+1, err)
			}
			arg.Value = converted
		default:
			return nil, err
		}
		args[i] = arg
	}
	return args, nil
}

func (s *stmt) QueryContext(ctx context.Context, args []driver.NamedValue) (driver.Rows, error) {
	code, err := s.run(ctx, args)
	if err != nil {
		return nil, err
	}
	return &rows{stmt: s, pending: code == C.MAPSQL_ROW}, nil
}

func (s *stmt) Exec(args []driver.Value) (driver.Result, error) {
	return s.ExecContext(context.Background(), ordinals(args))
}

func (s *stmt) Query(args []driver.Value) (driver.Rows, error) {
	return s.QueryContext(context.Background(), ordinals(args))
}

func ordinals(args []driver.Value) []driver.NamedValue {
	named := make([]driver.NamedValue, len(args))
	for i, value := range args {
		named[i] = driver.NamedValue{Ordinal: i + 1, Value: value}
	}
	return named
}

// result is a statement's changed-row count; -1 for one that changes no rows.
type result int64

func (r result) LastInsertId() (int64, error) {
	return 0, errors.New("mapsql: row IDs never appear in SQL, so there is no last insert ID")
}

func (r result) RowsAffected() (int64, error) {
	if r < 0 {
		return 0, nil
	}
	return int64(r), nil
}

// ----- Rows --------------------------------------------------------------------------------

type rows struct {
	stmt    *stmt
	pending bool // the first row is ready (the first step read it)
}

func (r *rows) Columns() []string {
	count := int(C.mapsql_column_count(r.stmt.handle))
	names := make([]string, count)
	for i := range names {
		names[i] = C.GoString(C.mapsql_column_name(r.stmt.handle, C.int(i)))
	}
	return names
}

// ColumnTypeDatabaseTypeName is the type as SQL writes it, without arguments: "DECIMAL".
func (r *rows) ColumnTypeDatabaseTypeName(index int) string {
	name := C.GoString(C.mapsql_column_decltype(r.stmt.handle, C.int(index)))
	if open := strings.IndexByte(name, '('); open >= 0 {
		return name[:open]
	}
	return name
}

func (r *rows) Close() error { return nil }

func (r *rows) Next(dest []driver.Value) error {
	handle := r.stmt.handle
	if handle == nil {
		return io.EOF
	}
	if !r.pending {
		code := C.mapsql_step(handle)
		if code == C.MAPSQL_DONE {
			return io.EOF
		}
		if code != C.MAPSQL_ROW {
			return errorFrom(r.stmt.conn.db, code)
		}
	}
	r.pending = false
	for i := range dest {
		dest[i] = columnValue(handle, C.int(i))
	}
	return nil
}

func columnValue(handle *C.mapsql_stmt, column C.int) driver.Value {
	if C.mapsql_column_is_null(handle, column) != 0 {
		return nil
	}
	switch C.mapsql_column_type(handle, column) {
	case C.MAPSQL_TYPE_BOOLEAN:
		return C.mapsql_column_int64(handle, column) != 0
	case C.MAPSQL_TYPE_SMALLINT, C.MAPSQL_TYPE_INTEGER, C.MAPSQL_TYPE_BIGINT:
		return int64(C.mapsql_column_int64(handle, column))
	case C.MAPSQL_TYPE_REAL, C.MAPSQL_TYPE_DOUBLE:
		return float64(C.mapsql_column_double(handle, column))
	case C.MAPSQL_TYPE_TEXT, C.MAPSQL_TYPE_VARCHAR:
		return C.GoStringN((*C.char)(C.mapsql_column_blob(handle, column)), C.mapsql_column_bytes(handle, column))
	case C.MAPSQL_TYPE_BLOB:
		return C.GoBytes(C.mapsql_column_blob(handle, column), C.mapsql_column_bytes(handle, column))
	case C.MAPSQL_TYPE_DATE:
		return parseTime("2006-01-02", C.GoString(C.mapsql_column_text(handle, column)))
	case C.MAPSQL_TYPE_TIMESTAMP:
		return parseTime("2006-01-02 15:04:05.999999", C.GoString(C.mapsql_column_text(handle, column)))
	default: // DECIMAL and TIME: their exact text
		return C.GoString(C.mapsql_column_text(handle, column))
	}
}

// parseTime reads MapSQL's own text, which always parses; a time.Time in UTC.
func parseTime(layout, text string) driver.Value {
	parsed, err := time.ParseInLocation(layout, text, time.UTC)
	if err != nil {
		return text
	}
	return parsed
}
