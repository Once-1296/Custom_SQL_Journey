# MapSQL

> SQL with a storage layout you choose: map each table to rows, columns or anything in between with a simple JSON file.

MapSQL is [Custom SQL Journey](https://once-1296.github.io/Custom_SQL_Journey/)'s database: written
from scratch in C++20, with no dependencies, around one idea: **each table's physical layout is
chosen by a small JSON layout map** (row-oriented, column-oriented, hybrid column groups or PAX),
while queries stay plain SQL.

**3.0** is the speed release: every workload faster than 2.2 (median 1.7×), level with SQLite on
lookups, ahead of SQLite, DuckDB and PostgreSQL on a social network's feeds and timelines, and all
of TPC-H answered. [The numbers](docs/results/benchmark-3.0.0.md), against every rival.

- **SQL + scripting:** joins, subqueries, aggregates, set operations, CTEs, views, constraints
  with cascades; variables, `IF`, `WHILE`, `FOR`, `TRY … CATCH`, stored functions and procedures.
- **ACID transactions:** `BEGIN`/`COMMIT`/`ROLLBACK`/savepoints over a page-level write-ahead log,
  one writer with snapshot readers (serializable), crash recovery checked at every I/O point.
- **Indexes and a planner:** B+tree, hash and zone maps; subqueries turned into joins, joins
  ordered by size, `ORDER BY ... LIMIT` read in index order; parallel scans, joins and aggregates.
- **Embedded or server:** open `file:shop.db` in your process or `mapsql://ada@host/shop` over an
  encrypted protocol (Noise NX, X25519, ChaCha20-Poly1305), through one C API.
- **Users, roles and privileges:** SCRAM-SHA-256 logins, `GRANT`/`REVOKE` on tables, columns and
  the database.
- **Bindings** for C, C++, Python (DB-API), JavaScript (Node, Bun, Deno), Go (`database/sql`) and
  Rust, each with transaction helpers.

**[Documentation](https://once-1296.github.io/Custom_SQL_Journey/latest/)** ·
**[Download](https://github.com/Once-1296/Custom_SQL_Journey/releases/latest)** ·
**[Where MapSQL fits](docs/results/case-studies.md)** ·
**[Benchmarks and test results](docs/results/index.md)** ·
**[Example apps](examples/apps/README.md)**

The finished v1 (`bsql`) lives on the [`bsql-archive`](https://github.com/Once-1296/Custom_SQL_Journey/tree/bsql-archive)
branch (v1.0.2).

## Quick start

Each language's package compiles MapSQL in:

```bash
pip install mapsql                                              # Python (DB-API 2.0)
npm install @once-1296/mapsql                                   # JavaScript: Node, Bun, Deno
cargo add mapsql                                                # Rust
go get github.com/Once-1296/Custom_SQL_Journey/bindings/go/v3   # Go (database/sql)
```

The shell, the server and the C library come in a bundle per system (Linux x86-64 and ARM64,
macOS, Windows) on the [releases page](https://github.com/Once-1296/Custom_SQL_Journey/releases/latest):

```bash
tar xzf mapsql-3.0.0-linux-x86_64.tar.gz && cd mapsql-3.0.0-linux-x86_64
export LD_LIBRARY_PATH=$PWD/lib PATH=$PWD/bin:$PATH
mapsql shop.db
```

```sql
CREATE TABLE orders (id BIGINT PRIMARY KEY, customer TEXT, amount DECIMAL(10, 2)) USING COLUMN;
INSERT INTO orders VALUES (1, 'ada', 19.90), (2, 'bob', 5.00), (3, 'ada', 7.50);
SELECT customer, count(*), sum(amount) FROM orders GROUP BY customer ORDER BY 3 DESC;
```

## Building from source

You need CMake 3.21 or newer, Ninja and a C++20 compiler. CI builds with GCC 14, Clang 18, Apple
Clang and MSVC 2022, on every push, with ASan and UBSan builds too.

```bash
cmake --preset release && cmake --build --preset release   # or: dev (Debug, -Werror), asan
ctest --preset release                                     # about 1,080 tests
./build/release/tools/cli/mapsql                           # the shell
./build/release/tools/server/mapsqld shop.db               # the server
```

The first configure downloads GoogleTest and SQLite (for the tests only: the library has no
dependencies). The bindings build when their tools are installed: Python 3.11+ with headers,
Node 18+, Go and Rust. `tools/verify.sh` runs the format check and four configurations;
`tests/bench/` is the benchmark against SQLite (and DuckDB and PostgreSQL with the `bench` preset),
`tools/perf/` the profiling and real-data tools.

## Repository layout

| Path | Contents |
|---|---|
| `src/` | The engine, built as `libmapsql_core` (static) and `libmapsql` (shared) |
| `include/` | `mapsql.h` (the C API) and `mapsql.hpp` (the C++ wrapper) |
| `tools/` | The `mapsql` shell, the `mapsqld` server, the amalgamation, release and docs scripts |
| `bindings/` | Python, JavaScript, Go and Rust |
| `tests/` | Unit tests, SQL and golden spec files, the SQLite differential test, crash tests, fuzzers, the benchmark |
| `examples/` | One program in all six languages, and five example apps |
| `docs/` | The documentation site's sources (MkDocs Material) |
| `plans/` | What comes next: [v4.0](plans/v4.0.md) |
| `documentation/` | The project book (LaTeX), continued from v1 |

[CONTRIBUTING.md](CONTRIBUTING.md) says how to report a bug, propose a change and send a pull
request; [SECURITY.md](SECURITY.md) how to report a vulnerability. What comes next is in
[plans/v4.0.md](plans/v4.0.md).

## License

MIT. See [LICENSE.md](LICENSE.md).
