#!/usr/bin/env python3
"""Compares two mapsql_bench --json files: each MapSQL workload's rate before and after, and each
against SQLite's in the same run.

    tools/perf/compare.py BEFORE.json AFTER.json [--rows 1000000] [--noise 0.07] [--gate]

With --gate it fails when a MapSQL workload is slower than before by more than `noise` (single
runs of loads and deletes vary by that much; repeated queries far less). That is the check run
before each push in v3.
"""

import argparse
import collections
import json
import sys


def load(path):
    by = collections.defaultdict(dict)  # (rows, workload) -> engine -> rate
    with open(path) as source:
        for m in json.load(source):
            by[(m["rows"], m["workload"])][m["engine"]] = m["rate"]
    return by


def fmt(rate):
    if rate >= 1e6:
        return f"{rate / 1e6:.2f}M"
    if rate >= 1e3:
        return f"{rate / 1e3:.1f}k"
    return f"{rate:.1f}"


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("before")
    parser.add_argument("after")
    parser.add_argument("--rows", type=int, help="only this table size")
    parser.add_argument("--noise", type=float, default=0.07)
    parser.add_argument("--gate", action="store_true")
    args = parser.parse_args()

    before, after = load(args.before), load(args.after)
    slower = []
    print(f"| rows | workload | engine | before | after | change | after ÷ SQLite |")
    print("|---:|---|---|---:|---:|---:|---:|")
    for key in sorted(after, key=lambda k: (k[0], list(after).index(k))):
        rows, workload = key
        if args.rows and rows != args.rows:
            continue
        sqlite = next((r for e, r in after[key].items() if e.startswith("SQLite")), None)
        for engine, rate in after[key].items():
            if not engine.startswith("MapSQL"):
                continue
            old = before.get(key, {}).get(engine)
            change = rate / old - 1 if old else None
            ratio = rate / sqlite if sqlite else None
            print(f"| {rows} | {workload} | {engine} | {fmt(old) if old else '-'} | {fmt(rate)} | "
                  f"{f'{change:+.0%}' if change is not None else '-'} | "
                  f"{f'{ratio:.2f}×' if ratio is not None else '-'} |")
            if change is not None and change < -args.noise:
                slower.append(f"{rows} rows, {workload}, {engine}: {change:+.0%}")
    if slower:
        print("\nSlower than before by more than the noise:")
        for line in slower:
            print(f"  {line}")
    sys.exit(1 if args.gate and slower else 0)


if __name__ == "__main__":
    main()
