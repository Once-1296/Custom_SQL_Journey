# MapSQL

> SQL with a storage layout you choose: map each table to rows, columns or anything in between with a simple JSON file.

MapSQL is version 2 of [Custom SQL Journey](https://once-1296.github.io/Custom_SQL_Journey/): a
database written from scratch in C++20, with no dependencies, around one idea: **each table's
physical layout is chosen by a small JSON layout map** (row-oriented, column-oriented, hybrid
column groups or PAX), while queries stay plain SQL.

- **SQL + scripting:** joins, subqueries, aggregates, set operations, CTEs, views, constraints
  with cascades; variables, `IF`, `WHILE`, `FOR`, `TRY … CATCH`, stored functions and procedures.
- **ACID transactions:** `BEGIN`/`COMMIT`/`ROLLBACK`/savepoints over a page-level write-ahead log,
  one writer with snapshot readers (serializable), crash recovery checked at every I/O point.
- **Indexes:** B+tree, hash and zone maps, chosen by the optimizer.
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

The finished v1 (`bsql`) lives on [`main`](https://github.com/Once-1296/Custom_SQL_Journey/tree/main)
and on the [`releases/v_1_0_1`](https://github.com/Once-1296/Custom_SQL_Journey/tree/releases/v_1_0_1)
branch.

## Quick start

Each language's package compiles MapSQL in:

```bash
pip install mapsql                                              # Python (DB-API 2.0)
npm install @once-1296/mapsql                                   # JavaScript: Node, Bun, Deno
cargo add mapsql                                                # Rust
go get github.com/Once-1296/Custom_SQL_Journey/bindings/go/v2   # Go (database/sql)
```

The shell, the server and the C library come in a bundle per system (Linux x86-64 and ARM64,
macOS, Windows) on the [releases page](https://github.com/Once-1296/Custom_SQL_Journey/releases/latest):

```bash
tar xzf mapsql-2.2.0-linux-x86_64.tar.gz && cd mapsql-2.2.0-linux-x86_64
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
ctest --preset release                                     # about 990 tests
./build/release/tools/cli/mapsql                           # the shell
./build/release/tools/server/mapsqld shop.db               # the server
```

The first configure downloads GoogleTest and SQLite (for the tests only: the library has no
dependencies). The bindings build when their tools are installed: Python 3.11+ with headers,
Node 18+, Go and Rust. `tools/verify.sh` runs the format check and four configurations;
`tests/bench/` is the benchmark against SQLite.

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
| `documentation/` | The project book (LaTeX), continued from v1 |

See [ROADMAP.md](ROADMAP.md) for how it was built, part by part, and [CONTRIBUTING.md](CONTRIBUTING.md)
for conventions.

## License

MIT. See [LICENSE.md](LICENSE.md).
