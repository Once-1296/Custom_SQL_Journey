"""The shop example in Python (examples/README.md): python shop.py URI, with MAPSQL_PASSWORD for a
server."""

import datetime
import os
import sys
from decimal import Decimal

import mapsql


def main(uri):
    with mapsql.connect(uri, os.environ.get("MAPSQL_PASSWORD")) as db:
        # 1. The tables.
        db.executescript(
            "CREATE TABLE customers (id BIGINT PRIMARY KEY, name TEXT NOT NULL);"
            "CREATE TABLE orders (id BIGINT PRIMARY KEY,"
            " customer BIGINT NOT NULL REFERENCES customers (id),"
            " amount DECIMAL(10, 2) NOT NULL, placed DATE NOT NULL, paid BOOLEAN NOT NULL)")

        # 2. Customers, with positional parameters.
        cursor = db.cursor()
        cursor.executemany("INSERT INTO customers VALUES (?, ?)",
                           [(1, "Ada"), (2, "Grace"), (3, "Linus")])
        print(f"inserted {cursor.rowcount} customers")

        # 3. Orders, with named parameters, exact decimals and dates.
        cursor.executemany(
            "INSERT INTO orders VALUES (:id, :customer, :amount, :placed, :paid)",
            [{"id": 1, "customer": 1, "amount": Decimal("19.99"),
              "placed": datetime.date(2026, 12, 1), "paid": True},
             {"id": 2, "customer": 1, "amount": Decimal("5.01"),
              "placed": datetime.date(2026, 12, 3), "paid": False},
             {"id": 3, "customer": 2, "amount": Decimal("120.00"),
              "placed": datetime.date(2026, 12, 2), "paid": True}])
        print(f"inserted {cursor.rowcount} orders")

        # 4. Totals.
        for name, count, total in db.execute(
                "SELECT c.name, count(o.id), sum(o.amount)"
                " FROM customers c LEFT JOIN orders o ON o.customer = c.id"
                " GROUP BY c.name ORDER BY c.name"):
            print(name, count, "NULL" if total is None else total)

        # 5. Typed values back: a Decimal, a date and a bool.
        for order_id, amount, placed, paid in db.execute(
                "SELECT id, amount, placed, paid FROM orders WHERE placed >= ? ORDER BY id",
                (datetime.date(2026, 12, 2),)):
            print(f"order {order_id} {amount} {placed.isoformat()} {str(paid).lower()}")

        # 6. An update.
        changed = db.execute("UPDATE orders SET paid = TRUE WHERE NOT paid").rowcount
        print(f"marked {changed} orders paid")

        # 7. An error, expected this time.
        try:
            db.execute("INSERT INTO orders VALUES (4, 99, 1.00, ?, FALSE)",
                       (datetime.date(2026, 12, 4),))
        except mapsql.IntegrityError as error:
            print(f"error {error.code_name}: {error}")

        # 8. A big integer: Python's int holds it exactly.
        (big,) = db.execute("SELECT 9007199254740993").fetchone()
        print(f"big {big}")


if __name__ == "__main__":
    main(sys.argv[1])
