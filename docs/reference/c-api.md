# The C API

`include/mapsql.h` is MapSQL's C API, and every language binding (Part 7) is built on it. It is
modeled on SQLite's, so the shape will be familiar: open a connection, prepare a statement, bind
its parameters, step through its rows, read their columns, finalize it.

```c
#include "mapsql.h"

mapsql_db *db = NULL;
if (mapsql_open("file:shop.db", NULL, &db) != MAPSQL_OK) {
    fprintf(stderr, "%s\n", mapsql_errmsg(db));
}
mapsql_exec(db, "CREATE TABLE items (id BIGINT PRIMARY KEY, name TEXT)");

mapsql_stmt *stmt = NULL;
mapsql_prepare(db, "INSERT INTO items VALUES (?, :name)", &stmt);
mapsql_bind_int64(stmt, 1, 1);
mapsql_bind_text(stmt, mapsql_bind_parameter_index(stmt, ":name"), "lamp", -1);
mapsql_step(stmt);                     /* MAPSQL_DONE */
mapsql_finalize(stmt);

mapsql_prepare(db, "SELECT id, name FROM items", &stmt);
while (mapsql_step(stmt) == MAPSQL_ROW) {
    printf("%lld %s\n", (long long)mapsql_column_int64(stmt, 0), mapsql_column_text(stmt, 1));
}
mapsql_finalize(stmt);
mapsql_close(db);
```

Link with the shared library `mapsql` (`libmapsql.so`, `.dylib` or `mapsql.dll`, which exports
the API and nothing else; CMake's `mapsql::shared`), with the static `mapsql_core` and the C++
standard library, or compile the amalgamation (`mapsql.cpp`, built by
`tools/amalgamate/amalgamate.py`) as C++20. A program using the Windows DLL defines `MAPSQL_DLL`.
The API is plain C; its functions never throw.

## Connections

`mapsql_open(uri, password, &db)` opens a connection. The URI says where the database is:

| URI | Opens |
|---|---|
| `file:PATH` or just `PATH` | the database file at PATH, created if it doesn't exist |
| `:memory:` | a new database in memory, gone when the connection closes |
| `mapsql://USER@HOST` or `mapsql://USER@HOST:PORT` | a [server](server.md) (port 5480 by default), logging in as USER with `password`, over an encrypted connection |

A file or memory URI may end with options, `?NAME=N&NAME=N`:

- `password_iterations=N`: the PBKDF2 rounds for passwords that `CREATE USER` and `ALTER USER`
  set (100 000 by default; lower only for tests). It counts only for a new database, which keeps
  the count in its file. Opening an existing database with a different count fails
  (`MAPSQL_INVALID_ARGUMENT`); change it with `mapsqld FILE --password-iterations N` (see
  [the server](server.md)).
- `cache_pages=N`: how many pages the connection keeps in memory (16 384 by default, 64 MiB of
  4 KiB pages). Memory is only taken as pages are read, so a small database uses little; a big
  one reads faster with more.
- `threads=N`: the threads a big scan under an aggregate may use (one per core by default; 1 for
  none besides the connection's own). See [parallel scans](../guide/performance.md#parallel-scans).
- `statement_timeout=MS`: the longest a statement may run, in milliseconds (no limit by default);
  see [stopping a statement](#stopping-a-statement).

A server URI may end with `?server_key=KEY`: the server's key as `mapsqld` prints it (64
hexadecimal digits). The connection then fails with `MAPSQL_PERMISSION_DENIED` unless the server
has that key, before logging in, so a server pretending to be the real one learns nothing (see
[encryption and the server's key](server.md#encryption-and-the-servers-key)).

`*db` is set even when opening fails, so `mapsql_errmsg(db)` can say why; close it either way.

The program behaves the same in both modes: the same calls, results and error codes, whether the
database is in the process or behind a server. A connection holds one session, so variables a
script declares at the top level (`LET x = 1`) stay visible to later calls on that connection.

## Running statements

- `mapsql_exec(db, sql)` runs a script: every statement in `sql`, in order, stopping at the first
  error. Rows are discarded.
- `mapsql_prepare(db, sql, &stmt)` prepares exactly one statement (a trailing `;` is fine). Text
  with two statements is `MAPSQL_INVALID_ARGUMENT`: run scripts with `mapsql_exec`.
- `mapsql_step(stmt)` runs the statement on its first call and returns `MAPSQL_ROW` for each row,
  then `MAPSQL_DONE` (and keeps returning `MAPSQL_DONE`). A statement with no rows, such as an
  `INSERT`, goes straight to `MAPSQL_DONE`. When one statement produces several results (a
  procedure call, a `FOR` loop), `mapsql_step` gives the rows of the last one that has columns.
- `mapsql_reset(stmt)` makes it ready to run again, keeping its bindings.
- `mapsql_finalize(stmt)` frees it, even after its connection has closed (nothing else may be
  done with it then).
- `mapsql_changes(db)` is the number of rows the last finished `INSERT`, `UPDATE` or `DELETE`
  changed; `mapsql_stmt_changes(stmt)` is the count for one statement, or -1 when it isn't an
  `INSERT`, `UPDATE` or `DELETE` (DB-API's `rowcount` needs the difference).
- `mapsql_in_transaction(db)` is 1 while a `BEGIN` on the connection waits for its `COMMIT` or
  `ROLLBACK`, else 0, as of the last statement that finished (over the network, as the server's
  last reply said). The bindings' transaction helpers are built on it.

The whole result of a statement is computed on the first step and kept, so a statement's rows
don't change if the table does while you step through them.

### Stopping a statement

- `mapsql_statement_timeout(db, ms)` limits each statement from then on to `ms` milliseconds (0,
  the default, for no limit; the URI's `?statement_timeout=MS` does the same). A statement that
  runs longer fails with `MAPSQL_INTERRUPTED` and the message "the statement ran longer than its
  time limit of 50 ms; make it do less, or raise the limit (statement_timeout)".
- `mapsql_interrupt(db)` may be called from any thread while another runs a statement on `db`:
  that statement fails with `MAPSQL_INTERRUPTED` ("the statement was interrupted"). With nothing
  running it does nothing; the next statement starts afresh. It returns a code only and sets no
  message, since the thread running the statement owns those.

A statement notices within a row group of a scan (2,048 rows by default), a batch of a join or a
step of a script's loop, and changes nothing: inside a transaction, the transaction goes on
without it. Sorting rows already read, or building a join's hash table, isn't stopped halfway.
Over the network both return `MAPSQL_NOT_SUPPORTED`: the server runs one statement at a time and
stops those that run past its own limit (`mapsqld --statement-timeout`, see
[the server](server.md#limits)).

## Parameters

Parameters are numbered as SQLite numbers them:

| Written | Number |
|---|---|
| `?` | one more than the largest number so far |
| `?N` | N (1 to 65535) |
| `:name` | the number the first `:name` got; a new name gets one more than the largest so far |

So in `SELECT ?, :a, ?5, ?, :a` the parameters are 1, 2, 5, 6 and 2. A parameter not bound is NULL.
`mapsql_bind_parameter_count` is the largest number, `mapsql_bind_parameter_index(stmt, ":a")` is
the number of a name (with its colon), or 0, and `mapsql_bind_parameter_name(stmt, n)` the name of
number n, or NULL for a positional one.

| Function | Binds |
|---|---|
| `mapsql_bind_null(stmt, n)` | NULL |
| `mapsql_bind_bool(stmt, n, v)` | a BOOLEAN (0 is FALSE) |
| `mapsql_bind_int64(stmt, n, v)` | a BIGINT |
| `mapsql_bind_double(stmt, n, v)` | a DOUBLE |
| `mapsql_bind_text(stmt, n, text, length)` | a TEXT (`length` in bytes, or -1 up to the NUL); copied |
| `mapsql_bind_blob(stmt, n, bytes, length)` | a BLOB; copied |
| `mapsql_bind_typed(stmt, n, type, text, length)` | a value of `type` (a `MAPSQL_TYPE_*`) written as text, read as `CAST(text AS type)` reads it; a DECIMAL keeps the scale written, with the most digits (`"12.30"` is DECIMAL(18, 2)), as an integer binds as BIGINT whatever its size |
| `mapsql_clear_bindings(stmt)` | NULL for every parameter |

A bound value behaves as a constant of its type written in the statement, so the usual
[conversions](types.md) apply: binding text where a number is needed is `MAPSQL_TYPE_ERROR`
when the statement runs. Binding resets a statement that has started.

Text never converts to a DECIMAL, DATE, TIME or TIMESTAMP by itself (a column of those types
refuses a TEXT), so exact decimals and dates go in through `mapsql_bind_typed`: it is how every
binding passes them.

### Batches

For loading many rows, bind each row's values and call `mapsql_add_batch` after each; then
`mapsql_run_batch` runs the statement once for every row added, in order, as one statement:
every row, or if one fails none of them (it returns the error, and the batch is emptied either
way). Then `mapsql_stmt_changes` gives the rows changed in all, and `mapsql_step` the rows the
runs returned (from `RETURNING`, or a query), if any. An `INSERT ... VALUES (?, ...)` takes the
whole batch in one run, which is several times faster than a step per row; other statements run
once per row, still as one statement. Through a server the batch crosses as Batch messages (about
16 MiB each) and runs as one statement there; a server from before 2.2 gets a statement per row
inside a savepoint (or a transaction, when none is open). `mapsql_reset` drops rows added but not
yet run, so a row that fails to bind can't leave earlier ones behind for the next batch.

```c
mapsql_stmt *insert;
mapsql_prepare(db, "INSERT INTO readings VALUES (?, ?)", &insert);
for (int i = 0; i < 1000; ++i)
{
    mapsql_bind_int64(insert, 1, i);
    mapsql_bind_double(insert, 2, i * 0.5);
    mapsql_add_batch(insert);
}
if (mapsql_run_batch(insert) != MAPSQL_DONE) { /* mapsql_errmsg(db) */ }
```

## Reading columns

Columns are counted from 0, and the functions read the current row (after `MAPSQL_ROW`).

| Function | Gives |
|---|---|
| `mapsql_column_count` | the number of columns |
| `mapsql_column_name` | the column's heading |
| `mapsql_column_type` | a `MAPSQL_TYPE_*` constant: the column's type (the same for every row) |
| `mapsql_column_decltype` | the type as SQL writes it: `"DECIMAL(5, 2)"`, `"VARCHAR(20)"` |
| `mapsql_column_is_null` | 1 when the value is NULL |
| `mapsql_column_int64` | integers and booleans as they are; DECIMAL, REAL and DOUBLE rounded half away from zero; anything else, and NULL, 0 |
| `mapsql_column_double` | numbers converted; anything else, and NULL, 0.0 |
| `mapsql_column_text` | any value as the shell shows it (`"9.50"`, `"1815-12-10"`, `"TRUE"`); NULL for NULL |
| `mapsql_column_blob`, `mapsql_column_bytes` | the bytes of a BLOB, TEXT or VARCHAR and their count; NULL for other types |

Pointers returned stay valid until the next `mapsql_step`, `mapsql_reset` or `mapsql_finalize`.
A column number out of range gives NULL or 0, never a crash.

## Errors

Every function that can fail returns a result code: `MAPSQL_OK` (0), or one of the codes below.
`mapsql_errcode(db)`, `mapsql_errmsg(db)` and `mapsql_error_offset(db)` give the last one on the
connection (or on any of its statements): its code, its message (the same text the shell prints),
and the byte offset in the statement's text it is about (-1 when it isn't about a place).
`mapsql_errstr(code)` names a code.

| Code | Value | Means |
|---|---|---|
| `MAPSQL_SYNTAX_ERROR` | 1 | the text doesn't match the grammar |
| `MAPSQL_NOT_FOUND` | 2 | no table, column, function, user, file... of that name |
| `MAPSQL_ALREADY_EXISTS` | 3 | the name is taken |
| `MAPSQL_TYPE_ERROR` | 4 | a value has the wrong type |
| `MAPSQL_DATA_ERROR` | 5 | division by zero, overflow, a failed conversion |
| `MAPSQL_CONSTRAINT_VIOLATION` | 6 | NOT NULL, UNIQUE, CHECK, FOREIGN KEY |
| `MAPSQL_IO_ERROR` | 7 | a file or the network failed |
| `MAPSQL_CORRUPTION` | 8 | the database file is damaged |
| `MAPSQL_BUSY` | 9 | another connection holds a lock |
| `MAPSQL_PERMISSION_DENIED` | 10 | a wrong user name or password, or not allowed |
| `MAPSQL_INVALID_ARGUMENT` | 11 | the API was called wrongly |
| `MAPSQL_NOT_SUPPORTED` | 12 | valid, but not implemented yet |
| `MAPSQL_INTERNAL` | 13 | a bug in MapSQL |
| `MAPSQL_RESOURCE_EXHAUSTED` | 14 | out of memory, buffer frames... |
| `MAPSQL_RAISED` | 15 | a script's `RAISE`; the message is the one raised |
| `MAPSQL_INTERRUPTED` | 16 | `mapsql_interrupt`, or the statement's time limit (3.0) |
| `MAPSQL_ROW` | 100 | `mapsql_step`: a row is ready |
| `MAPSQL_DONE` | 101 | `mapsql_step`: the statement has finished |

The values are fixed: bindings compare against them, so they never change.

## A server in the process

`mapsql_server_start(uri, address, port, &server)` runs a [server](server.md) inside the
program, on a thread of its own: what `mapsqld` does, for tests and for programs that want to
share their database. `mapsql_server_port` gives the port it got (pass 0 to pick a free one),
`mapsql_server_errmsg` why it didn't start, and `mapsql_server_stop` stops and frees it.

A library built with `-DMAPSQL_OMIT_NETWORK=ON` (embedded only) keeps these functions, but
`mapsql_server_start` answers `MAPSQL_NOT_SUPPORTED`, as does `mapsql_open` with a `mapsql://`
URI.

## Threads

A connection and its statements belong to one thread at a time. Different connections may be
used from different threads, and several may open the same file: each has its own transactions,
reading a snapshot, and one at a time may write (the others get `MAPSQL_BUSY` and can retry).
Another process can't open a file this one has open: it gets `MAPSQL_BUSY`.

## Later decisions

Reviewed and accepted on 2026-12-26.

Made while building Part 6.

| Decision | Alternatives | Why |
|---|---|---|
| The connection handle is `mapsql_db` | `mapsql`, as SQLite's is `sqlite3` | A C type named `mapsql` clashes with the C++ namespace `mapsql` in the library's own sources |
| Result codes are the engine's error codes (1 to 15), frozen; `MAPSQL_ROW` and `MAPSQL_DONE` are 100 and 101, as in SQLite | Separate API codes mapped from the engine's | One list, so an error means the same thing everywhere; the values never change |
| Parameters are numbered as SQLite numbers them; an unbound one is NULL | Refuse to run with unbound parameters | Programs written against SQLite work unchanged |
| A bound value's type is checked when the statement runs, not at prepare | Infer parameter types at prepare and convert on bind | Inference needs the binder to type unknowns; checking at run gives the same errors as a constant would |
| The first `mapsql_step` computes the whole result and keeps it | A cursor streaming the executor's batches | Simple, and the rows can't change under the caller; a large result costs memory. A cursor can replace it without changing the API |
| A statement with several results (a procedure, a loop) steps through the last one that has columns | The first; or all of them in turn | The last result is what a script "answers"; the others are visible through the shell |
| `mapsql_column_int64` rounds DECIMAL, REAL and DOUBLE half away from zero; other types give 0 | Truncate, as C's cast does; or an error | The same rounding as `CAST(... AS BIGINT)`; no error path keeps the column functions simple, as SQLite's are |
| `mapsql_column_text` gives any value as the shell shows it | Only TEXT and VARCHAR | Printing a row needs one call per column whatever the types |
| `?password_iterations=N` in a file URI sets PBKDF2's rounds when the database is created (100 000 by default); a different count for an existing database is an error | A fixed count; the URI's count used for new passwords every time it's given | Tests run with 1 000 so logins take milliseconds. One count per database keeps every user's login challenge alike (see the server chapter) |
| `mapsql_bind_typed` reads typed text, and a DECIMAL keeps the scale written | One function per type (`bind_decimal`, `bind_date`, ...); binding a scaled integer | One function covers every type the bindings lack natively; text keeps decimals exact and is what each language already has |
| `mapsql_stmt_changes` and `mapsql_bind_parameter_name` (Part 7) | Counting in the bindings | DB-API's rowcount and binding by mapping need them; SQLite has the same pair |
| The shared library exports only `mapsql_*`, through hidden visibility and a version script | Exporting everything | Nothing internal leaks, so the C++ standard library inside it can't clash with a program's |
| The amalgamation is generated by a Python 3 script and is C++20 | A CMake script; a C-compatible amalgamation | Python is everywhere CI runs; the library is C++, and its C API is what bindings call |
