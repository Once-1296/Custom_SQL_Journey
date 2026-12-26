# C++

`include/mapsql.hpp` is a header-only wrapper over the C API, in namespace `mapsql::cpp`:
`Database`, `Statement` and `Server` own their handles, and every failure throws
`mapsql::cpp::Error` (with `Code()`, `CodeName()`, `Offset()`).

```bash
c++ -std=c++20 my_program.cpp -I$MAPSQL/include -L$MAPSQL/lib -lmapsql -o my_program
```

## A complete program

The shop example: tables, positional and named parameters, exact decimals and dates, a
report, an update, a constraint error, and an integer too big for a double.
It prints exactly [`examples/expected.txt`](https://github.com/Once-1296/Custom_SQL_Journey/blob/v2/part_11/examples/expected.txt),
embedded and against a server, on every build.

```cpp
--8<-- "examples/cpp/shop.cpp"
```

## Transactions

```cpp
db.Transaction([&] {                       // COMMIT when it returns, ROLLBACK if it throws
    db.Exec("UPDATE accounts SET balance = balance - 10 WHERE id = 1");
    db.Exec("UPDATE accounts SET balance = balance + 10 WHERE id = 2");
});

mapsql::cpp::Transaction tx(db);           // or by hand: rolls back unless committed
db.Exec("DELETE FROM sessions");
tx.Commit();
```
