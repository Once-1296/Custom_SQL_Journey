#!/usr/bin/env python3
"""Instructions per operation for each profiling workload, counted under Cachegrind.

Each workload runs twice under `valgrind --tool=cachegrind --cache-sim=no`, once with no
iterations and once with N, both after the same single warm-up run (which reads the table's pages
into the cache) and with the same random numbers, so the difference divided by N is what one
operation executes. Unlike a timing, the count is the same on every run
and every machine with the same compiler, which is why CI checks it.

    tools/perf/instructions.py --profile build/release/tests/mapsql_profile [--check FILE]
                               [--update FILE] [--json OUT] [--tolerance 0.03] [--only NAMES]

--check compares with the counts FILE holds for this compiler (mapsql_profile --version names
it, for example gcc-14) and fails if any workload executes more than `tolerance` above them.
--update writes this run's counts into FILE for this compiler.

--allocations counts heap allocations per operation instead, under DHAT (`--tool=dhat`), the
same way: what one operation asks malloc and operator new for, exactly.
"""

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile

# (name, engine, layout, workload, rows, iterations): small tables, so the whole set runs in a few
# minutes under Cachegrind. "after-load" runs in the process that loaded the table.
WORKLOADS = [
    ("row/pk", "mapsql", "row", "pk", 20000, 2000),
    ("row/pk-after-load", "mapsql", "row", "pk", 20000, 2000),
    ("row/index", "mapsql", "row", "index", 20000, 2000),
    ("row/range", "mapsql", "row", "range", 20000, 300),
    ("row/update", "mapsql", "row", "update", 20000, 1000),
    ("row/prepare", "mapsql", "row", "prepare", 20000, 500),
    ("row/group", "mapsql", "row", "group", 20000, 3),
    ("row/filter", "mapsql", "row", "filter", 20000, 3),
    ("row/scan", "mapsql", "row", "scan", 20000, 3),
    ("row/window", "mapsql", "row", "window", 20000, 100),
    ("row/batchload", "mapsql", "row", "batchload", 20000, 1),
    ("row/load", "mapsql", "row", "load", 5000, 1),
    ("column/pk", "mapsql", "column", "pk", 20000, 2000),
    ("column/update", "mapsql", "column", "update", 20000, 1000),
    ("column/group", "mapsql", "column", "group", 20000, 3),
    ("column/filter", "mapsql", "column", "filter", 20000, 3),
    ("column/window", "mapsql", "column", "window", 20000, 100),
    ("column/batchload", "mapsql", "column", "batchload", 20000, 1),
]


def count(profile, directory, engine, layout, workload, rows, iterations, same_process,
          allocations=False):
    """Instructions the whole process executes, or with `allocations` the heap blocks it asks for."""
    tool = (["--tool=dhat", "--dhat-out-file=/dev/null"] if allocations else
            ["--tool=cachegrind", "--cache-sim=no", "--cachegrind-out-file=/dev/null"])
    command = ["valgrind", *tool, profile, "--engine", engine, "--layout", layout, "--workload", workload,
               "--rows", str(rows), "--iterations", str(iterations), "--warmup", "1",
               "--dir", directory, "--fresh"] + (["--same-process"] if same_process else [])
    done = subprocess.run(command, capture_output=True, text=True)
    if done.returncode != 0:
        sys.exit(f"instructions.py: {' '.join(command)} failed:\n{done.stderr}")
    pattern = r"Total:\s+[\d,]+ bytes in ([\d,]+) blocks" if allocations else r"I\s+refs:\s+([\d,]+)"
    match = re.search(pattern, done.stderr)
    if not match:
        sys.exit(f"instructions.py: no count in Valgrind's output:\n{done.stderr}")
    return int(match.group(1).replace(",", ""))


def measure(profile, only, allocations=False):
    results = {}
    with tempfile.TemporaryDirectory(prefix="mapsql-instructions-") as directory:
        for name, engine, layout, workload, rows, iterations in WORKLOADS:
            if only and name not in only:
                continue
            same = name.endswith("after-load")
            base = count(profile, directory, engine, layout, workload, rows, 0, same, allocations)
            total = count(profile, directory, engine, layout, workload, rows, iterations, same,
                          allocations)
            operations = rows * iterations if workload in ("load", "batchload") else iterations
            what = "allocations" if allocations else "instructions"
            # Allocations are few per operation: keep a decimal.
            results[name] = round((total - base) / operations, 1 if allocations else None)
            print(f"{name:20} {results[name]:>14,} {what} per operation", flush=True)
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--profile", required=True, help="the mapsql_profile binary")
    parser.add_argument("--check", help="fail if a count rises above this file's")
    parser.add_argument("--update", help="write this run's counts into this file")
    parser.add_argument("--json", help="write this run's counts here")
    parser.add_argument("--tolerance", type=float, default=0.03)
    parser.add_argument("--only", help="comma-separated workload names")
    parser.add_argument("--allocations", action="store_true",
                        help="count heap allocations (DHAT) instead of instructions")
    args = parser.parse_args()

    compiler = subprocess.run([args.profile, "--version"], capture_output=True, text=True,
                              check=True).stdout.strip()
    only = set(args.only.split(",")) if args.only else set()
    print(f"Counting with {compiler} (tolerance {args.tolerance:.0%})")
    results = measure(args.profile, only, args.allocations)
    if args.json:
        with open(args.json, "w") as out:
            json.dump({"compiler": compiler,
                       "allocations" if args.allocations else "instructions": results}, out, indent=2)

    failed = False
    if args.check:
        with open(args.check) as source:
            baseline = json.load(source).get(compiler)
        if baseline is None:
            print(f"\n{args.check} has no counts for {compiler} yet; add these with --update.")
        else:
            print(f"\nAgainst {args.check} ({compiler}):")
            for name, value in results.items():
                before = baseline.get(name)
                if before is None:
                    print(f"  {name:20} new")
                    continue
                change = value / before - 1
                mark = "ok"
                if change > args.tolerance:
                    mark = "MORE ALLOCATIONS" if args.allocations else "MORE INSTRUCTIONS"
                    failed = True
                print(f"  {name:20} {before:>14,} -> {value:>14,}  {change:+7.1%}  {mark}")
    if args.update:
        data = {}
        if os.path.exists(args.update):
            with open(args.update) as source:
                data = json.load(source)
        data[compiler] = dict(sorted({**data.get(compiler, {}), **results}.items()))
        with open(args.update, "w") as out:
            json.dump(dict(sorted(data.items())), out, indent=2)
            out.write("\n")
        print(f"\nWrote the {compiler} counts to {args.update}.")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
