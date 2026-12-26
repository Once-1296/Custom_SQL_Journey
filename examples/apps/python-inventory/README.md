# Python inventory

A shop's back end in about 100 lines of DB-API code (`inventory.py`): products with stock that a
CHECK constraint keeps from going below zero, orders whose lines take stock, a low-stock list and
a sales report. Placing an order is one transaction, so an order that runs out of stock halfway
leaves nothing behind. The same code runs on MapSQL and on Python's `sqlite3`.

```bash
PYTHONPATH=$MAPSQL/python python3 load_test.py [ORDERS ...]   # default 2000 20000
```

`load_test.py` places the orders (each a synced transaction, as a web shop's would be), looks up
order totals through an index, and runs the sales report. MapSQL runs twice: with the order lines
stored row by row, and in its column layout (`USING COLUMN`), which the report reads.

What to look at in [RESULTS.md](RESULTS.md): orders a second are bounded by the disk's sync for
both engines; the sales report is where the column layout pays off as the order lines grow.
