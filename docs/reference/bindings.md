# Language bindings

MapSQL can be used from six languages. Every binding is built on the [C API](c-api.md), so all
of them take the same URIs (`file:PATH`, `PATH`, `:memory:`, `mapsql://USER@HOST[:PORT]` with a
password), report the same errors (a code name such as `ConstraintViolation`, the message, and
the byte offset in the statement), and behave the same embedded and against a
[server](server.md). The [examples](https://github.com/Once-1296/Custom_SQL_Journey/blob/v3.0.0/examples/README.md) are one program written in all six,
and the test suite checks that each prints the same output in both modes.

| Language | Install | Use it as |
|---|---|---|
| C | the release bundle, or the amalgamation | the [C API](c-api.md), `include/mapsql.h` |
| C++ | the same | header-only RAII classes in `mapsql::cpp`, `include/mapsql.hpp` |
| Python | `pip install mapsql` | `import mapsql`, a DB-API 2.0 driver |
| JavaScript | `npm install @once-1296/mapsql` | `require('@once-1296/mapsql')`, for Node, Bun and Deno |
| Go | `go get github.com/Once-1296/Custom_SQL_Journey/bindings/go/v3` | a `database/sql` driver named `mapsql` |
| Rust | `cargo add mapsql` | the crates `mapsql` (safe) and `mapsql-sys` (raw) |

## Packages

Every package compiles MapSQL in from its **amalgamation** (the whole library in one
`mapsql.cpp`, made by `tools/amalgamate`), with the machine's own C++20 compiler, so installing
one needs nothing else, on Linux, macOS (13.3 or later) and Windows alike:

| Package | How MapSQL gets in | Prebuilt |
|---|---|---|
| `mapsql` on PyPI | the extension module compiles the amalgamation (scikit-build-core) | wheels for CPython 3.11–3.14 on Linux x86-64 and ARM64, macOS 14+ (ARM64, x86-64) and Windows x64; elsewhere pip builds the sdist |
| `@once-1296/mapsql` on npm | the addon compiles it (node-gyp) | addons for Linux x64 and arm64 (glibc), macOS arm64 and x64, Windows x64, inside the package; elsewhere its install script builds one |
| `mapsql-sys` and `mapsql` on crates.io | the `bundled` feature (the default) compiles it with the `cc` crate | none needed |
| the Go module `.../bindings/go/v3` | cgo compiles `mapsql_amalgamation.cpp`, which the module's release tags carry | none needed |

In a checkout of the repository, `tools/package/prepare.py` puts the amalgamation into each
package's folder (ignored by git), after which each builds as it does on a user's machine;
`.github/workflows/release.yml` makes every platform's wheels, npm addons, crates and bundles on
a release tag, and CI's packages job tests each package, built that way, on Linux, macOS and
Windows. MapSQL's own CMake build still builds and tests the bindings in the tree against the
library it builds (on Windows: C, C++ and Python; CI's packages job covers the others there).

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
an empty `std::optional` for NULL. Transactions: `mapsql::cpp::Transaction tx(db);` runs BEGIN and
rolls back when destroyed unless `tx.Commit()` ran; `db.Transaction([&] { ... })` commits when the
function returns and rolls back if it throws; `db.InTransaction()` says whether one is open.
Batches: `statement.BindAll(...).AddBatch()` for each row, then `statement.RunBatch()` (the rows
changed; see [batches](c-api.md#batches)).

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
taking a mapping. `mapsql.connect(uri, password=None)`; cursors have `execute`, `executemany`
(in batches of a thousand rows, through [`mapsql_run_batch`](c-api.md#batches): a batch that
fails changes nothing, those before it stay in the transaction),
`fetchone`, `fetchmany`, `fetchall`, iteration, `description` (the type code is the type as SQL
writes it, which compares equal to `STRING`, `NUMBER`, `DATETIME` and `BINARY`; a DECIMAL's
precision and scale are filled in) and `rowcount` (-1 for a statement that changes no rows).
`Connection.execute` and `executescript` are shortcuts, and `with` closes the connection.

Transactions follow PEP 249: autocommit is off, so the first statement after connecting,
`commit()` or `rollback()` starts a transaction (an implicit `BEGIN`, which isn't sent before your
own `BEGIN`, `COMMIT`, `ROLLBACK`, `SAVEPOINT` or `RELEASE`), `commit()` makes it permanent,
`rollback()` undoes it, and closing without committing rolls back. `connect(uri,
autocommit=True)` (or setting `db.autocommit`) makes each statement commit by itself instead.
`db.in_transaction` says whether one is open. `executescript` commits what is open first, then
runs the script as written, as `sqlite3` does. `with mapsql.connect(...) as db:` commits when the
block ends normally, rolls back if it raises, and closes. Errors follow PEP 249's classes (`IntegrityError` for a constraint,
`ProgrammingError` for bad SQL, `DataError`, `OperationalError`, ...; `RaisedError` for a script's
RAISE), each with `code`, `code_name` and `offset`. A `datetime` with a time zone is refused:
MapSQL's TIMESTAMP has none. The GIL is released while a statement runs.

## JavaScript

```js
const { Database, decimal } = require('@once-1296/mapsql');

const db = Database.open('file:shop.db');
db.exec('CREATE TABLE items (id BIGINT PRIMARY KEY, price DECIMAL(8, 2))');
db.prepare('INSERT INTO items VALUES (?, ?)').run(1, decimal('19.90'));
for (const item of db.prepare('SELECT id, price FROM items').iterate()) console.log(item);
```

A Node-API addon, so Node, Bun and Deno all load it; the calls are synchronous. `prepare` gives a
statement with `run` (returning `{ changes }`), `get`, `all` and `iterate`; values go in order,
or as one object for `:name` parameters. Rows are objects keyed by column name, or arrays with
`{ arrays: true }`. `index.d.ts` has the types. `statement.runBatch(rows)` runs it once per row (arrays of values,
or objects for `:name` parameters) as one statement, every row or none, and returns `{ changes }`
for all of them.

The package carries addons built for the common platforms (`prebuilds/<platform>-<arch>/`), so
`npm install`, `bun add` and `deno add npm:@once-1296/mapsql` need no compiler. Elsewhere its install script
builds one with node-gyp (a C++20 compiler and Python), when npm runs it: newer npm versions
ask first (`npm install-scripts approve @once-1296/mapsql`). `MAPSQL_NODE_ADDON` names an addon to load
instead.

Integers come back as numbers, and one beyond ±(2⁵³ − 1) throws a `RangeError` instead of
silently losing digits; `{ bigint: true }` (on `Database.open` or `prepare`) reads every integer
as a BigInt. A whole number binds as a BIGINT and any other as a DOUBLE. `decimal()`, `date()`,
`time()` and `timestamp()` mark text as those types, and a `Date` binds as a TIMESTAMP in UTC.
Errors are `MapsqlError`s with `code` (the name), `errno` and `offset`.

## Go

```go
import (
    "database/sql"
    mapsql "github.com/Once-1296/Custom_SQL_Journey/bindings/go/v3"
)

db, err := sql.Open("mapsql", "file:shop.db")
_, err = db.Exec("INSERT INTO items VALUES (?, ?)", 1, mapsql.Decimal("19.90"))
```

A `database/sql` driver over cgo. For a server with a password, use
`sql.OpenDB(mapsql.NewConnector(uri, password))`. `db.Exec` without arguments also runs scripts
(which report 0 rows affected); parameters are positional or `sql.Named`. Errors are
`*mapsql.Error` (with `CodeName`, `Message`, `Offset`); `db.Begin()` and `BeginTx` give a
`*sql.Tx` (MapSQL's transactions are serializable, so `LevelDefault`, `LevelSerializable` and
`LevelSnapshot` are accepted and weaker levels or `ReadOnly` refused with `NotSupported`), and
`LastInsertId` always does (row IDs never appear in SQL).

Batches: pass `mapsql.Batch{{1, "lamp"}, {2, "desk"}}` as `Exec`'s only argument, on a `DB`,
`Conn`, `Tx` or prepared `Stmt`. The statement runs once per row as one statement, every row or
none; `RowsAffected` counts them all, and a row's values go in as `Exec` takes them (`sql.Named`
for `:name` parameters).

`database/sql` keeps a pool of connections, and each connection to `:memory:` is a database of
its own: call `db.SetMaxOpenConns(1)` for an in-memory database. The module path ends in `/v3`,
as Go asks of a version 3. Without build tags cgo compiles MapSQL into the program from the
amalgamation (on Windows, with MinGW-w64's GCC; the C++ runtime is linked in). The tag
`mapsql_shared` links the shared library `libmapsql` instead, and `mapsql_static` the static
`libmapsql_core`: show cgo the header and library with `CPATH` and `LIBRARY_PATH` (cgo's
`CGO_CFLAGS` can't hold paths with spaces).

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
`db.transaction()?` gives a `Transaction` guard: `commit()` or `rollback()` it, and dropping it
uncommitted rolls back; `db.in_transaction()` says whether one is open. A `Connection` may move
to another thread but isn't shared between threads. Batches: `statement.add_batch(params![...])?`
for each row, then `statement.run_batch()?` (the rows changed in all; every row or none).

MapSQL is compiled into the program by `mapsql-sys`'s default `bundled` feature (the `cc` crate,
with MSVC, GCC or Clang). With `MAPSQL_LIB_DIR` set, it links the build of MapSQL there instead:
`libmapsql`, or with the `static` feature `libmapsql_core`.

## Decisions

The user chose, at the start of Part 7: integers in JavaScript as numbers that throw a
`RangeError` when unsafe, with BigInt as an option; DECIMAL exact in every language (Python's
`Decimal`, exact text elsewhere); Python as a C extension module rather than `ctypes`; and Rust
last.

## Later decisions

Reviewed and accepted on 2026-12-26.

Made while building Part 7.

| Decision | Alternatives | Why |
|---|---|---|
| C++ classes live in `mapsql::cpp` | `mapsql` | The library's own classes use `mapsql`; the same names in a public header would break C++'s one-definition rule in programs that link the static library |
| JavaScript is synchronous | Promises, with the work on Node's thread pool | MapSQL runs one statement at a time until Part 9, and better-sqlite3 shows a synchronous API is what embedded use wants; an async API can come with concurrency |
| JavaScript, Go (TIME) and Rust get dates as text; Go gets DATE and TIMESTAMP as `time.Time` in UTC | JavaScript `Date`s; a date crate in Rust | A JavaScript `Date` is an instant in a time zone, the wrong thing for a DATE; Rust's standard library has no date type and the crate takes no dependencies; Go's `time.Time` is what `database/sql` code expects |
| A JavaScript `Date` and a Go `time.Time` bind as a TIMESTAMP in UTC; Python refuses a `datetime` with a time zone | Local time; refusing everywhere | An instant has one honest naive form, UTC; Python's naive datetimes are the norm there, so a zoned one is more likely a mistake |
| A whole JavaScript number binds as BIGINT, any other as DOUBLE | Always DOUBLE | `WHERE id = ?` with 3 should compare integers |
| A parameter over 2 GiB is a `DataError` in every binding (security issue 11) | 64-bit lengths in the C API | A cast to `int` used to cut such a value, or make it negative, which the C API reads as "up to the first NUL" (past the end of a Rust string); the server's messages stop at 1 GiB anyway |
| Python connections close at the end of `with` (since Part 11, after committing, or rolling back if the block raised) | Commit at the end without closing, as `sqlite3` does | sqlite3's behaviour surprises people; committing first means a `with` block never silently loses its work |
| Go's `db.Exec` without arguments runs a script when the text holds several statements | Only single statements | Creating a schema in one call is what Go programs do |
| The JavaScript, Go and Rust bindings aren't built on Windows yet | Building them now | Each needs a different toolchain detail on Windows (`node.lib`, MinGW for cgo, matching C runtimes); packaging, when it comes, does it once |
| Bindings are tested from CMake (`ctest`), staging Python and JavaScript in the build tree and linking Go and Rust statically | Each language's own packaging | Everything is checked by one command, before packages exist |

Made while adding the transaction helpers (Part 11).

| Decision | Alternatives | Why |
|---|---|---|
| Python's autocommit is off by default: an implicit `BEGIN` before the first statement after connecting, `commit()` or `rollback()` | On by default | PEP 249 says autocommit must start off; it is what psycopg and Python 3.12's `sqlite3` (with `autocommit=False`) do, and `executemany` then commits once instead of per row |
| No implicit `BEGIN` before a statement that is itself `BEGIN`, `COMMIT`, `ROLLBACK`, `SAVEPOINT` or `RELEASE` | Always one, as psycopg does | Running your own transaction statements through `execute` keeps working |
| JavaScript's `db.transaction(fn)` returns a wrapped function, and nests with savepoints | A callback that runs at once | better-sqlite3's API, which JavaScript users of embedded databases know |
| Go accepts the default, serializable and snapshot isolation levels and refuses the others and `ReadOnly` | Accept any level and give serializable | A program that asks for read committed expects never to be refused for a conflict, which serializable transactions can be (`Busy`); `ReadOnly` would promise a check MapSQL doesn't make. Refusing says so at `BeginTx`, not later |
| The server ends each reply after login with a byte saying whether a transaction is open, so `mapsql_in_transaction` needs no round trip | A separate status request | A binding checks it before every statement (Python's implicit `BEGIN`), so it must be free |

## Decisions pending review (Part 13)

The user chose, at the start of Part 13: the wheels, addons and bundles made by a release
workflow on a tag, PyPI through trusted publishing, and the first npm and crates.io uploads by
hand from their own accounts. They chose the npm name `mapsql`; npm refused it at the first
upload as too close to `mssql` and `mysql`, and they chose `@once-1296/mapsql` (matching the GitHub name
and the Go module's path).

| Decision | Alternatives | Why |
|---|---|---|
| Every package compiles MapSQL from the amalgamation with the user's compiler | Linking an installed `libmapsql`; shipping prebuilt libraries per platform | Nothing to install first, the same way on every platform; the C runtime always matches the language's (MSVC's for Rust, MinGW's for Go), which is what kept JavaScript, Go and Rust off Windows |
| Wheels per CPython version (3.11–3.14), not one stable-ABI wheel | The limited API (abi3): one wheel per platform | The extension uses the datetime C API and static types, which abi3 lacks; cibuildwheel makes the per-version wheels at no extra effort |
| Wheels and the Windows addon link the C runtime statically | Bundling `msvcp140.dll` (delvewheel) | Python doesn't ship `msvcp140.dll`; node-gyp links statically by default too |
| macOS builds target 14 (wheels, addons, bundles) and 13.3 at the least (Rust, which sets cc's target) | macOS 11 | MapSQL formats floats with `std::to_chars`, which Apple's C++ library has from 13.3 |
| One npm package carrying every platform's addon (`prebuilds/`), with an install script that builds one only when none loads | A package per platform as optional dependencies (esbuild's way); downloading an addon on install (prebuild-install) | One package to publish and name; works offline and where install scripts don't run (Bun, Deno, newer npm) |
| Linux addons and bundles are built in manylinux_2_28 | Ubuntu 24.04 (glibc 2.39) | They load on glibc 2.28 and later, the same systems Node 18+ runs on |
| The Go module is `.../bindings/go/v3` in the same repository, tagged `bindings/go/vX.Y.Z` | A repository of its own; `+incompatible` versions | Go requires `/vN` for a major version N of 2 or more; a subdirectory module keeps everything in one place |
| The amalgamation is committed for Go only on a release's tag, as `bindings/go/mapsql_amalgamation.cpp` in the package's own folder | Committing it on every branch; in a subfolder | `go get` can only build what the tag holds, but the 1.6 MB file would churn the history at every change; Go's build cache only notices changes to files in the package's folder |
| Without a build tag the Go driver compiles MapSQL in; `mapsql_shared` and `mapsql_static` link a build | Linking the shared library by default (2.1) | What `go get` gives must work with nothing installed |
| `mapsql-sys`'s `bundled` feature is on by default, and `MAPSQL_LIB_DIR` overrides it | Off by default (rusqlite's way) | A Rust user without MapSQL installed gets a working build; the tree's own tests set `MAPSQL_LIB_DIR` |
| Batches in Go are a `mapsql.Batch` argument to `Exec` | A function taking a `*sql.Conn` | Works on a `DB`, `Conn`, `Tx` and `Stmt` alike, through `database/sql`'s own calls |
| `mapsql_reset` drops a batch not yet run | Keeping it until `mapsql_run_batch` | A row that failed to bind left the rows before it waiting, and the next batch on the statement inserted them too (seen in Python's `executemany`) |
| Every manifest carries MapSQL's version, set at once by `tools/release/set_version.py` and checked by `prepare.py` | Versions per package | One release, one version everywhere |

