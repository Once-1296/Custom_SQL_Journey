#!/usr/bin/env python3
"""The bindings benchmark in Python: MapSQL's binding against sqlite3, the standard library's.

    bench.py mapsql|sqlite DB SPEC

SPEC (written by run.py) has one query a line: name, a file of parameter values (one a line, or
-), 1 to run them all in one transaction, and the SQL, separated by tabs. Prints a line per
query: name, the best of three passes in seconds, the rows, and the sum of their first column.
"""

import sys
import time


def main():
    store, path, spec = sys.argv[1:4]
    if store == "mapsql":
        import mapsql
        connection = mapsql.connect(path, autocommit=True)
    else:
        import sqlite3
        connection = sqlite3.connect(path, isolation_level=None)
    for line in open(spec):
        name, params, transaction, sql = line.rstrip("\n").split("\t")
        values = [(int(v),) for v in open(params).read().split()] if params != "-" else [()]
        best, rows, checksum = None, 0, 0
        for _ in range(3):
            rows = checksum = 0
            cursor = connection.cursor()
            start = time.perf_counter()
            if transaction == "1":
                cursor.execute("BEGIN")
            for value in values:
                cursor.execute(sql, value)
                for row in cursor.fetchall():
                    rows += 1
                    checksum += row[0] if isinstance(row[0], int) else 0
            if transaction == "1":
                cursor.execute("COMMIT")
            seconds = time.perf_counter() - start
            best = seconds if best is None else min(best, seconds)
        print(f"{name}\t{best:.6f}\t{rows}\t{checksum}", flush=True)


if __name__ == "__main__":
    main()
