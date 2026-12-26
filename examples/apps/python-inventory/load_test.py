"""Runs the same inventory workload on MapSQL and on sqlite3, and prints what each managed.

    python load_test.py [ORDERS ...]      (default: 2000 20000)

Each run places ORDERS orders of one to five lines (each order its own transaction, synced to
disk: what a web shop does), checks every order's total, lists low stock, and runs the sales
report over all the order lines many times. MapSQL runs twice: with the order lines stored row by
row, and in its column layout, which the report reads faster. The files go in ./load_test_data on
a real disk (not tmpfs, where syncing is free).
"""

import os
import random
import shutil
import sqlite3
import sys
import time

import mapsql
from inventory import Inventory, OutOfStock

DATA = os.path.join(os.getcwd(), "load_test_data")
PRODUCTS = 1000


def connect(engine):
    path = os.path.join(DATA, f"{engine}.db")
    if engine == "sqlite":
        db = sqlite3.connect(path)
        db.execute("PRAGMA journal_mode = WAL")
        db.execute("PRAGMA synchronous = FULL")  # sync every commit, as MapSQL does
        return db
    return mapsql.connect(path)


def run(engine, orders):
    shutil.rmtree(DATA, ignore_errors=True)
    os.makedirs(DATA)
    db = connect("sqlite" if engine == "sqlite" else "mapsql")
    shop = Inventory(db, " USING COLUMN" if engine == "MapSQL column" else "")
    rng = random.Random(1226)
    shop.create_schema()
    shop.add_products(PRODUCTS, rng)

    start = time.perf_counter()
    refused = 0
    for order in range(orders):
        items = [(rng.randrange(PRODUCTS), 1 + rng.randrange(5))
                 for _ in range(1 + rng.randrange(5))]
        try:
            shop.place_order(order, rng.randrange(500), items, order)
        except OutOfStock:
            refused += 1
        if order % 500 == 499:
            shop.restock(rng.randrange(PRODUCTS), 500)
    placing = time.perf_counter() - start

    start = time.perf_counter()
    totals = sum(shop.order_total(order) or 0 for order in range(0, orders, 10))
    lookups = time.perf_counter() - start

    start = time.perf_counter()
    for _ in range(20):
        report = shop.sales_report()
    reporting = (time.perf_counter() - start) / 20
    low = shop.low_stock(60)
    db.close()
    checksum = (refused, totals, tuple(report), tuple(low))
    return {"orders/s": orders / placing, "total lookups/s": (orders // 10) / lookups,
            "report ms": reporting * 1000}, checksum


def main(sizes):
    for orders in sizes:
        print(f"\n### {orders} orders\n")
        print("| Engine | orders/s | order totals/s | sales report (ms) |")
        print("|---|---:|---:|---:|")
        answers = set()
        for engine in ("MapSQL row", "MapSQL column", "sqlite"):
            result, checksum = run(engine, orders)
            answers.add(repr(checksum))
            name = f"sqlite3 {sqlite3.sqlite_version}" if engine == "sqlite" else engine
            print(f"| {name} | {result['orders/s']:.0f} | {result['total lookups/s']:.0f} |"
                  f" {result['report ms']:.2f} |")
        print(f"\nThe same answers everywhere: {'yes' if len(answers) == 1 else 'NO'}")
    shutil.rmtree(DATA, ignore_errors=True)


if __name__ == "__main__":
    main([int(arg) for arg in sys.argv[1:]] or [2000, 20000])
