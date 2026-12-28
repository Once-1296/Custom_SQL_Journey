# Getting started

## Install

=== "A language's package"

    ```bash
    pip install mapsql                                              # Python
    npm install @once-1296/mapsql                                   # JavaScript
    cargo add mapsql                                                # Rust
    go get github.com/Once-1296/Custom_SQL_Journey/bindings/go/v2   # Go
    ```

    Each compiles MapSQL in: nothing else to install. [Languages](languages/index.md) has a
    guide and a complete program for each.

=== "Release bundle"

    Download the bundle for your system from the
    [latest release](https://github.com/Once-1296/Custom_SQL_Journey/releases/latest): Linux
    (x86-64, ARM64; glibc 2.28 or later), macOS 14 or later (Apple silicon, Intel) or Windows
    (x64). On Linux or macOS:

    ```bash
    tar xzf mapsql-2.2.0-linux-x86_64.tar.gz
    cd mapsql-2.2.0-linux-x86_64
    export MAPSQL=$PWD LD_LIBRARY_PATH=$PWD/lib PATH=$PWD/bin:$PATH   # DYLD_LIBRARY_PATH on macOS
    ```

    It holds `bin/mapsql` (the shell) and `bin/mapsqld` (the server), the shared and static
    libraries in `lib/`, `include/mapsql.h` and `include/mapsql.hpp`, and the example apps in
    `examples/apps/`. (The Windows bundle is a zip, with `mapsql.exe`, `mapsqld.exe`,
    `mapsql.dll` and its import library.)

=== "From source"

    You need CMake 3.21+, Ninja and a C++20 compiler (CI builds with GCC 14, Clang 18, Apple
    Clang and MSVC 2022). The bindings build when their tools are installed: Python 3.11+ with
    headers, Node 18+, Go 1.22+, Rust (cargo).

    ```bash
    git clone https://github.com/Once-1296/Custom_SQL_Journey.git
    cd Custom_SQL_Journey && git checkout v2.2.0
    cmake --preset release && cmake --build --preset release
    ctest --preset release          # about 990 tests
    ```

    The shell is `build/release/tools/cli/mapsql`, the server
    `build/release/tools/server/mapsqld`, the libraries are in `build/release/src`, and the
    Python and Node packages are staged in `build/release/bindings/*/stage`.

    For an embedded-only library, add `-DMAPSQL_OMIT_NETWORK=ON` when you configure. That build
    leaves out the server, `mapsql://` connections and their cryptography, and is about 12%
    smaller.

=== "One file (amalgamation)"

    `mapsql-2.2.0-amalgamation.zip` holds `mapsql.h`, `mapsql.hpp` and `mapsql.cpp`: compile
    `mapsql.cpp` into your program (C++20) and you have all of MapSQL, embedded.

    ```bash
    c++ -std=c++20 -O2 -c mapsql.cpp && c++ -std=c++20 my_program.cpp mapsql.o -o my_program
    ```

## The shell

```bash
mapsql shop.db
```

```sql
CREATE TABLE products (id BIGINT PRIMARY KEY, name TEXT NOT NULL,
                       price DECIMAL(8, 2) CHECK (price > 0));
INSERT INTO products VALUES (1, 'lamp', 19.90), (2, 'desk', 120.00);
SELECT name, price FROM products WHERE price < 50;
```

Statements end at `;`. Dot-commands do the rest: `.tables`, `.schema`, `.mode table|csv|json`,
`.nullvalue TEXT`, `.read FILE`, and `.ast on` to see how a statement parses. Errors point at the
place in your statement:

```text
error: there is no column prize
 --> <stdin>:1:8
  |
1 | SELECT prize FROM products;
  |        ^^^^^
```

## From a program

Every language opens the same URIs: `file:shop.db` (or just `shop.db`) for a file in your
process, `:memory:` for a database that disappears with the connection, and
`mapsql://ada@host:5480/shop` for a server.

=== "Python"

    ```python
    import mapsql

    with mapsql.connect("file:shop.db") as db:          # commits at the end of the block
        for name, price in db.execute("SELECT name, price FROM products WHERE price < ?", (50,)):
            print(name, price)                           # lamp 19.90 (a Decimal)
    ```

=== "JavaScript"

    ```js
    const { Database } = require('@once-1296/mapsql');
    const db = Database.open('file:shop.db');
    console.log(db.prepare('SELECT name, price FROM products WHERE price < ?').all(50));
    ```

=== "Go"

    ```go
    db, _ := sql.Open("mapsql", "file:shop.db")
    rows, _ := db.Query("SELECT name, price FROM products WHERE price < ?", 50)
    ```

=== "Rust"

    ```rust
    let db = mapsql::Connection::open("file:shop.db")?;
    for row in db.prepare("SELECT name FROM products")?.query(mapsql::params![])? {
        println!("{}", row?.get::<String>(0)?);
    }
    ```

=== "C++"

    ```cpp
    auto db = mapsql::cpp::Database::Open("file:shop.db");
    for (auto rows = db.Prepare("SELECT name FROM products"); rows.Step();)
        std::cout << *rows.Text(0) << '\n';
    ```

=== "C"

    ```c
    mapsql_db *db;
    mapsql_open("file:shop.db", NULL, &db);
    mapsql_exec(db, "INSERT INTO products VALUES (3, 'chair', 45.00)");
    mapsql_close(db);
    ```

The [language guides](languages/index.md) have complete programs.

## Next

- Store a table the way its queries read it: [Choosing a layout](guide/layouts.md).
- Make lookups fast: [Indexes](guide/indexes.md).
- Change several things at once, safely: [Transactions](guide/transactions.md).
- Share a database over the network: [Running a server](guide/server.md).
