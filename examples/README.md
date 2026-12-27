# Examples

The same small program in every language MapSQL has a binding for: a shop's customers and
orders. Each version does the same steps and prints exactly [`expected.txt`](expected.txt), in
embedded mode and against a server; `tools/examples/run_example.py` checks that, and the test
suite runs it for every language.

| Language | Program | Binding |
|---|---|---|
| C | [`c/shop.c`](c/shop.c) | `include/mapsql.h` |
| C++ | [`cpp/shop.cpp`](cpp/shop.cpp) | `include/mapsql.hpp` |
| Python | [`python/shop.py`](python/shop.py) | `bindings/python` (`import mapsql`) |
| JavaScript | [`javascript/shop.js`](javascript/shop.js) | `bindings/node` (`require('@once-1296/mapsql')`) |
| Go | [`go/shop.go`](go/shop.go) | `bindings/go` (`database/sql`) |
| Rust | [`rust/src/main.rs`](rust/src/main.rs) | `bindings/rust` (the `mapsql` crate) |

Each program takes the database's URI as its argument, and the password (for a `mapsql://` URI)
from the environment variable `MAPSQL_PASSWORD`:

```text
shop file:shop.db
MAPSQL_PASSWORD=secret shop mapsql://ada@localhost:5480
```

## The steps

1. **Create the tables** in one script:

   ```sql
   CREATE TABLE customers (id BIGINT PRIMARY KEY, name TEXT NOT NULL);
   CREATE TABLE orders (id BIGINT PRIMARY KEY,
                        customer BIGINT NOT NULL REFERENCES customers (id),
                        amount DECIMAL(10, 2) NOT NULL, placed DATE NOT NULL,
                        paid BOOLEAN NOT NULL);
   ```

2. **Insert three customers** with one prepared statement and positional parameters,
   `INSERT INTO customers VALUES (?, ?)`: (1, Ada), (2, Grace), (3, Linus). Print
   `inserted 3 customers`, counting the changed rows the binding reports.

3. **Insert three orders** with named parameters,
   `INSERT INTO orders VALUES (:id, :customer, :amount, :placed, :paid)`, passing the amount as
   the language's exact decimal and the date as its date type where it has them:

   | id | customer | amount | placed | paid |
   |---|---|---|---|---|
   | 1 | 1 | 19.99 | 2026-12-01 | true |
   | 2 | 1 | 5.01 | 2026-12-03 | false |
   | 3 | 2 | 120.00 | 2026-12-02 | true |

   Print `inserted 3 orders`.

4. **Total each customer's orders**, printing `NAME COUNT TOTAL` per row (NULL as `NULL`):

   ```sql
   SELECT c.name, count(o.id), sum(o.amount)
   FROM customers c LEFT JOIN orders o ON o.customer = c.id
   GROUP BY c.name ORDER BY c.name
   ```

5. **Read typed values back**: `SELECT id, amount, placed, paid FROM orders WHERE placed >= ?
   ORDER BY id`, with the date 2026-12-02 as the parameter. Print `order ID AMOUNT DATE PAID`,
   formatting the language's own values: the amount with its two decimals, the date as
   YYYY-MM-DD, and `true` or `false`.

6. **Update**: `UPDATE orders SET paid = TRUE WHERE NOT paid`; print `marked N orders paid`.

7. **Handle an error**: insert order 4 for customer 99, which doesn't exist. Print
   `error CODE: MESSAGE` with the error's code name and message.

8. **A big integer**: `SELECT 9007199254740993` (2⁵³ + 1, beyond what a double holds); print
   `big VALUE`. JavaScript needs its `bigint` option for this one.
