# MapSQL

> SQL with a storage layout you choose: map each table to rows, columns or anything in between with a simple JSON file.

MapSQL is version 2 of [Custom SQL Journey](https://once-1296.github.io/Custom_SQL_Journey/). v1 was `bsql` ("basic SQL"), a learning engine. v2 is a from-scratch C++20 rewrite aimed at real use:

- **Layout maps:** a JSON file decides how a table is physically stored (row-oriented, column-oriented, hybrid column groups or PAX) and which indexes it has. Queries stay plain SQL.
- **SQL + scripting:** standard SQL plus a procedural layer (variables, control flow, functions).
- **Embedded or server:** open a database file in-process or connect to a `mapsqld` server through the same API.
- **Bindings** for C, C++, Python, JavaScript/TypeScript, Rust and Go.
- **ACID transactions**, access control (`GRANT`/`REVOKE`) and large-scale randomized correctness testing.

> [!WARNING]
> v2 is under construction on the `v2/part_N` branches and is not usable yet.
> The finished v1 lives on [`main`](https://github.com/Once-1296/Custom_SQL_Journey/tree/main) and in the v1.0.1 release.

See [ROADMAP.md](ROADMAP.md) for the plan and decisions, and [CONTRIBUTING.md](CONTRIBUTING.md) for conventions.

## Building

You need CMake 3.21 or newer, Ninja and a C++20 compiler. CI builds with GCC 14, Clang 18, Apple Clang and MSVC 2022.

```bash
cmake --preset dev            # configure a Debug build (other presets: release, asan, fuzz)
cmake --build --preset dev    # build
ctest --preset dev            # run the tests
./build/dev/tools/cli/mapsql  # the shell
```

The first configure downloads GoogleTest. The `fuzz` preset (Clang only) builds the libFuzzer
targets in `tests/fuzz/`.

## The shell

`mapsql` reads statements from the terminal, a pipe (`mapsql < script.sql`) or the command line
(`mapsql -c 'SELECT 1'`). Statements end with `;` and may span lines. For now the shell parses
statements and reports syntax errors; running them arrives with the query engine (Part 4).
`.help` lists the shell's commands, such as `.ast` to show syntax trees.

## Repository layout

| Path | Contents |
|---|---|
| `src/` | The engine, built as the `mapsql_core` library |
| `tools/cli/` | The `mapsql` shell |
| `tests/` | Test suites: unit tests, readable lexer and parser cases, fuzzers |
| `cmake/` | Shared build settings |
| `docs/` | Documentation, starting with the [language reference](docs/index.md) |
| `documentation/` | The project book (LaTeX), continued from v1 |

## License

MIT. See [LICENSE.md](LICENSE.md).
