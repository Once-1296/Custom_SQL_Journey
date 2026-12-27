# mapsql-sys

Raw bindings to the C API of [MapSQL](https://once-1296.github.io/Custom_SQL_Journey/latest/), a
SQL database whose physical storage layout you choose. Use the safe
[`mapsql`](https://crates.io/crates/mapsql) crate unless you need the C functions themselves;
[`mapsql.h`](https://github.com/Once-1296/Custom_SQL_Journey/blob/v2/part_13/include/mapsql.h)
says what each one does.

How MapSQL gets linked:

| Features | Environment | Links |
|---|---|---|
| `bundled` (the default) | | MapSQL compiled from the amalgamation that the crate carries, with your C++20 compiler (the `cc` crate) |
| any | `MAPSQL_LIB_DIR=<dir>` | the shared `libmapsql` in that directory (a build of MapSQL's `src/` or a release bundle's `lib/`) |
| `static` | `MAPSQL_LIB_DIR=<dir>` | the static `libmapsql_core` there, and the C++ standard library |

On macOS the bundled build targets 13.3 or later (MapSQL formats numbers with `std::to_chars`).
On Windows it links `bcrypt` and `ws2_32`, and MSVC's C++ runtime.

MIT licence · [Source](https://github.com/Once-1296/Custom_SQL_Journey)
