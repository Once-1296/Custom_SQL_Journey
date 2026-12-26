# Language bindings

MapSQL can be used from six languages. Every binding is built on the [C API](c-api.md), so all
of them take the same URIs (`file:PATH`, `PATH`, `:memory:`, `mapsql://USER@HOST[:PORT]` with a
password), report the same errors (a code name such as `ConstraintViolation`, the message, and
the byte offset in the statement), and behave the same embedded and against a
[server](server.md). The [examples](../../examples/README.md) are one program written in all six,
and the test suite checks that each prints the same output in both modes.

| Language | Where | Use it as |
|---|---|---|
| C | `include/mapsql.h` | the [C API](c-api.md) |
| C++ | `include/mapsql.hpp` | header-only RAII classes in `mapsql::cpp` |
| Python | `bindings/python` | `import mapsql`, a DB-API 2.0 driver |
| JavaScript | `bindings/node` | `require('mapsql')`, for Node, Bun and Deno |
| Go | `bindings/go` | a `database/sql` driver named `mapsql` |
| Rust | `bindings/rust` | the crates `mapsql` (safe) and `mapsql-sys` (raw) |

Packages for each language's registry (PyPI, npm, crates.io, Go modules) come in Part 11; until
then each binding is built from this repository by CMake, which builds the ones whose tools are
installed. On Windows only C, C++ and (in release builds) Python are built so far.

## Values

How each MapSQL type looks in each language. Where a language has no exact decimal or date type,
the value is its exact text, so nothing is rounded on the way.

| MapSQL | Python | JavaScript | Go | Rust |
|---|---|---|---|---|
| NULL | `None` | `null` | `nil` | `Value::Null`, `None` |
| BOOLEAN | `bool` | `boolean` | `bool` | `bool` |
| SMALLINT, INTEGER, BIGINT | `int` | `number`, or `bigint` (see below) | `int64` | `i64` |
| REAL, DOUBLE | `float` | `number` | `float64` | `f64` |
| DECIMAL | `decimal.Decimal` | text: `'19.90'` | text; `mapsql.Decimal` going in | text: `Value::Decimal` |
| TEXT, VARCHAR | `str` | `string` | `string` | `String` |
| BLOB | `bytes` | `Buffer` | `[]byte` | `Vec<u8>` |
| DATE | `datetime.date` | text: `'2026-12-24'` | `time.Time` (UTC); `mapsql.Date` going in | text: `Value::Date` |
| TIME | `datetime.time` | text | text; `mapsql.Time` going in | text: `Value::Time` |
| TIMESTAMP | `datetime.datetime` | text; a `Date` goes in as UTC | `time.Time` (UTC) | text: `Value::Timestamp` |

C and C++ read any value as text (`mapsql_column_text`) or as a number, and pass decimals and
dates as typed text (`mapsql_bind_typed`; `mapsql::cpp::Typed` in C++).

A text or blob parameter can be at most 2147483647 bytes (2 GiB), since the C API takes lengths
as `int`. Every binding refuses a longer one with a `DataError` ("a value longer than
2147483647 bytes can't be bound") rather than cutting it; in C, pass the length yourself and keep
under the limit.

## C++

```cpp
#include "mapsql.hpp"
using namespace mapsql::cpp;

Database db = Database::Open("file:shop.db");
db.Exec("CREATE TABLE items (id BIGINT PRIMARY KEY, price DECIMAL(8, 2))");
db.Prepare("INSERT INTO items VALUES (?, ?)").BindAll(1, Typed{MAPSQL_TYPE_DECIMAL, "19.90"}).Run();
for (Statement rows = db.Prepare("SELECT id, price FROM items"); rows.Step();)
    std::cout << rows.Int64(0) << ' ' << *rows.Text(1) << '\n';
```

`Database`, `Statement` and `Server` own their handles and free them when destroyed. Every
failure throws `mapsql::cpp::Error`, with `Code()`, `CodeName()`, `what()` and `Offset()`.
`Bind` takes `nullptr`, `bool`, any integer, `double`, text, `Blob{bytes}`, `Typed{type, text}`
and `std::optional` of those, by number or by `":name"`; `BindAll` binds in order. `Text(i)` is
an empty `std::optional` for NULL.

## Python

```python
import mapsql
from decimal import Decimal

with mapsql.connect("file:shop.db") as db:
    db.execute("CREATE TABLE items (id BIGINT PRIMARY KEY, price DECIMAL(8, 2))")
    db.execute("INSERT INTO items VALUES (?, ?)", (1, Decimal("19.90")))
    for item_id, price in db.execute("SELECT id, price FROM items"):
        print(item_id, price)
```

A DB-API 2.0 (PEP 249) driver, as a C extension module: `apilevel` "2.0", `threadsafety` 1
(threads may share the module, not a connection), `paramstyle` "qmark", with `:name` parameters
taking a mapping. `mapsql.connect(uri, password=None)`; cursors have `execute`, `executemany`,
`fetchone`, `fetchmany`, `fetchall`, iteration, `description` (the type code is the type as SQL
writes it, which compares equal to `STRING`, `NUMBER`, `DATETIME` and `BINARY`; a DECIMAL's
precision and scale are filled in) and `rowcount` (-1 for a statement that changes no rows).
`Connection.execute` and `executescript` are shortcuts, and `with` closes the connection.

Each statement commits by itself unless a `BEGIN` statement starts a transaction, which
`COMMIT` or `ROLLBACK` statements end (they work through `execute` in every binding). The DB-API
`commit()` still does nothing and there is no `rollback()` yet: they need the C API to say
whether a transaction is open, which comes next. Errors follow PEP 249's classes (`IntegrityError` for a constraint,
`ProgrammingError` for bad SQL, `DataError`, `OperationalError`, ...; `RaisedError` for a script's
RAISE), each with `code`, `code_name` and `offset`. A `datetime` with a time zone is refused:
MapSQL's TIMESTAMP has none. The GIL is released while a statement runs.

## JavaScript

```js
const { Database, decimal } = require('mapsql');

const db = Database.open('file:shop.db');
db.exec('CREATE TABLE items (id BIGINT PRIMARY KEY, price DECIMAL(8, 2))');
db.prepare('INSERT INTO items VALUES (?, ?)').run(1, decimal('19.90'));
for (const item of db.prepare('SELECT id, price FROM items').iterate()) console.log(item);
```

A Node-API addon, so Node, Bun and Deno all load it; the calls are synchronous. `prepare` gives a
statement with `run` (returning `{ changes }`), `get`, `all` and `iterate`; values go in order,
or as one object for `:name` parameters. Rows are objects keyed by column name, or arrays with
`{ arrays: true }`. `index.d.ts` has the types.

Integers come back as numbers, and one beyond ±(2⁵³ − 1) throws a `RangeError` instead of
silently losing digits; `{ bigint: true }` (on `Database.open` or `prepare`) reads every integer
as a BigInt. A whole number binds as a BIGINT and any other as a DOUBLE. `decimal()`, `date()`,
`time()` and `timestamp()` mark text as those types, and a `Date` binds as a TIMESTAMP in UTC.
Errors are `MapsqlError`s with `code` (the name), `errno` and `offset`.

## Go

```go
import (
    "database/sql"
    mapsql "github.com/Once-1296/Custom_SQL_Journey/bindings/go"
)

db, err := sql.Open("mapsql", "file:shop.db")
_, err = db.Exec("INSERT INTO items VALUES (?, ?)", 1, mapsql.Decimal("19.90"))
```

A `database/sql` driver over cgo. For a server with a password, use
`sql.OpenDB(mapsql.NewConnector(uri, password))`. `db.Exec` without arguments also runs scripts
(which report 0 rows affected); parameters are positional or `sql.Named`. Errors are
`*mapsql.Error` (with `CodeName`, `Message`, `Offset`); `Begin` still fails (run `BEGIN`,
`COMMIT` and `ROLLBACK` with `Exec` on one connection, through `db.Conn`, meanwhile), and
`LastInsertId` always does (row IDs never appear in SQL).

`database/sql` keeps a pool of connections, and each connection to `:memory:` is a database of
its own: call `db.SetMaxOpenConns(1)` for an in-memory database. It links the shared library
`libmapsql`, or with the build tag `mapsql_static` the static `libmapsql_core`; show cgo the
header and library with `CPATH` and `LIBRARY_PATH` (cgo's `CGO_CFLAGS` can't hold paths with
spaces).

## Rust

```rust
use mapsql::{params, Connection, Value};

let db = Connection::open("file:shop.db")?;
db.prepare("INSERT INTO items VALUES (?, ?)")?
    .execute(params![1, Value::Decimal("19.90".into())])?;
for row in db.prepare("SELECT id, price FROM items")?.query(params![])? {
    let row = row?;
    println!("{} {}", row.get::<i64>(0)?, row.get::<String>(1)?);
}
```

Two crates without dependencies: `mapsql-sys` declares the C API, and `mapsql` is safe on top. A
`Statement` borrows its `Connection`, so the compiler rules out using one after the connection
is gone. `execute` returns the rows changed (-1 for a statement that changes none), `query` an
iterator of `Result<Row>`, `query_row` the first row. `Row::get::<T>` reads `i64`, `f64`,
`bool`, `String` (text, or a decimal's or date's exact text), `Vec<u8>`, `Option<T>` and `Value`.
A `Connection` may move to another thread but isn't shared between threads. The build links
`libmapsql`, or with the `static` feature `libmapsql_core`, from `MAPSQL_LIB_DIR`.

## Decisions

The user chose, at the start of Part 7: integers in JavaScript as numbers that throw a
`RangeError` when unsafe, with BigInt as an option; DECIMAL exact in every language (Python's
`Decimal`, exact text elsewhere); Python as a C extension module rather than `ctypes`; and Rust
last.

## Decisions pending review

Made while building Part 7.

| Decision | Alternatives | Why |
|---|---|---|
| C++ classes live in `mapsql::cpp` | `mapsql` | The library's own classes use `mapsql`; the same names in a public header would break C++'s one-definition rule in programs that link the static library |
| JavaScript is synchronous | Promises, with the work on Node's thread pool | MapSQL runs one statement at a time until Part 9, and better-sqlite3 shows a synchronous API is what embedded use wants; an async API can come with concurrency |
| JavaScript, Go (TIME) and Rust get dates as text; Go gets DATE and TIMESTAMP as `time.Time` in UTC | JavaScript `Date`s; a date crate in Rust | A JavaScript `Date` is an instant in a time zone, the wrong thing for a DATE; Rust's standard library has no date type and the crate takes no dependencies; Go's `time.Time` is what `database/sql` code expects |
| A JavaScript `Date` and a Go `time.Time` bind as a TIMESTAMP in UTC; Python refuses a `datetime` with a time zone | Local time; refusing everywhere | An instant has one honest naive form, UTC; Python's naive datetimes are the norm there, so a zoned one is more likely a mistake |
| A whole JavaScript number binds as BIGINT, any other as DOUBLE | Always DOUBLE | `WHERE id = ?` with 3 should compare integers |
| A parameter over 2 GiB is a `DataError` in every binding (security issue 11) | 64-bit lengths in the C API | A cast to `int` used to cut such a value, or make it negative, which the C API reads as "up to the first NUL" (past the end of a Rust string); the server's messages stop at 1 GiB anyway |
| Python connections close at the end of `with` | Commit at the end, as `sqlite3` does | There is nothing to commit until Part 9, and sqlite3's behaviour surprises people |
| Python's `commit()` does nothing and there is no `rollback()` until Part 9 | A `rollback()` that fails | PEP 249 makes rollback optional for databases without transactions |
| Go's `db.Exec` without arguments runs a script when the text holds several statements | Only single statements | Creating a schema in one call is what Go programs do |
| The JavaScript, Go and Rust bindings aren't built on Windows yet | Building them now | Each needs a different toolchain detail on Windows (`node.lib`, MinGW for cgo, matching C runtimes); Part 11's packaging does it once |
| Bindings are tested from CMake (`ctest`), staging Python and JavaScript in the build tree and linking Go and Rust statically | Each language's own packaging | Everything is checked by one command, before packages exist |
