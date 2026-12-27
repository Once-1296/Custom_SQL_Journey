# Languages

MapSQL has one C API (`include/mapsql.h`) and a binding on top of it for each language. Every
binding opens the same URIs (`file:…`, `:memory:`, `mapsql://user@host:port/db`), embedded or
against a server, and every one runs the same shop program, checked against the same expected
output in both modes on every build.

| Language | Install | Style |
|---|---|---|
| [C](c.md) | the release bundle, or the amalgamation | SQLite-like: open, prepare, bind, step, column |
| [C++](cpp.md) | the same (`mapsql.hpp` is header only) | RAII classes, exceptions, `Transaction` |
| [Python](python.md) | `pip install mapsql` | DB-API 2.0 (PEP 249) |
| [JavaScript](javascript.md) | `npm install @once-1296/mapsql` (Node, Bun, Deno) | better-sqlite3-like, synchronous |
| [Go](go.md) | `go get github.com/Once-1296/Custom_SQL_Journey/bindings/go/v2` | the standard `database/sql` API |
| [Rust](rust.md) | `cargo add mapsql` | a safe API, borrow-checked statements |

Every package compiles MapSQL in, so there is nothing else to install
([how](../reference/bindings.md#packages)).

How each type looks in each language, and every API detail, is in the
[bindings reference](../reference/bindings.md); the C functions in the
[C API reference](../reference/c-api.md).

Values that need care everywhere: **DECIMAL** is exact (Python's `Decimal`, exact text elsewhere,
never a float); **dates and times** are `date`/`time`/`datetime` in Python, `time.Time` for DATE
and TIMESTAMP in Go, text in JavaScript and Rust; **integers** beyond ±2⁵³ throw a `RangeError` in
JavaScript unless you ask for BigInts.
