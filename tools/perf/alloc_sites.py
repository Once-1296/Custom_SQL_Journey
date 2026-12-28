#!/usr/bin/env python3
"""Where one operation of a workload allocates: DHAT's allocation sites for N iterations minus
those for none, per operation, deepest MapSQL frames first.

    tools/perf/alloc_sites.py --profile build/prof/tests/mapsql_profile --layout row \\
        --workload update --iterations 500 [--depth 3] [--rows 20000]

Use the prof build (symbols, frame pointers): frames then show file:line. Standard-library frames
(allocators, vector growth) are skipped, so each line names the MapSQL code that asked. For the
load workloads an iteration is a whole load, so divide by --rows for a row's share.
"""

import argparse
import json
import re
import subprocess
import sys
import tempfile
from collections import Counter

FRAME = re.compile(r"0x[0-9A-F]+: (.*?) \((.*)\)$")


def ours(frame):
    """A MapSQL frame: a mapsql:: function, or code in a .cpp file (lambdas, helpers)."""
    match = FRAME.match(frame)
    return bool(match) and (match.group(1).startswith("mapsql::") or
                            match.group(2).split(":")[0].endswith(".cpp"))


def short(frame):
    match = FRAME.match(frame)
    if not match:
        return frame[:80]
    function = re.sub(r"\(.*", "", match.group(1))
    function = function.replace("mapsql::", "").replace("(anonymous namespace)::", "")
    return f"{function[-60:]} {match.group(2).split('/')[-1]}"


def sites(path, depth):
    data = json.load(open(path))
    frames = data["ftbl"]
    counts = Counter()
    for point in data["pps"]:
        stack = [frames[i] for i in point["fs"]]
        kept = [frame for frame in stack if ours(frame)] or stack
        counts[" <- ".join(short(frame) for frame in kept[:depth])] += point["tbk"]  # blocks
    return counts


def run(args, directory, iterations, out):
    command = ["valgrind", "--tool=dhat", f"--dhat-out-file={out}", args.profile,
               "--engine", "mapsql", "--layout", args.layout, "--workload", args.workload,
               "--rows", str(args.rows), "--iterations", str(iterations), "--warmup", "1",
               "--dir", directory, "--fresh"]
    done = subprocess.run(command, capture_output=True, text=True)
    if done.returncode != 0:
        sys.exit(f"alloc_sites.py: {' '.join(command)} failed:\n{done.stderr}")


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--profile", required=True, help="a mapsql_profile binary")
    parser.add_argument("--layout", default="row")
    parser.add_argument("--workload", required=True)
    parser.add_argument("--iterations", type=int, default=500)
    parser.add_argument("--rows", type=int, default=20000)
    parser.add_argument("--depth", type=int, default=3, help="frames shown per site")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="mapsql-alloc-sites-") as directory:
        run(args, directory, 0, f"{directory}/base.json")
        run(args, directory, args.iterations, f"{directory}/run.json")
        base = sites(f"{directory}/base.json", args.depth)
        more = sites(f"{directory}/run.json", args.depth)
    per_operation = {site: (count - base.get(site, 0)) / args.iterations
                     for site, count in more.items()}
    print(f"{sum(per_operation.values()):.2f} allocations per operation")
    for site, count in sorted(per_operation.items(), key=lambda item: -item[1]):
        if count < 0.05:
            break
        print(f"{count:7.2f}  {site}")


if __name__ == "__main__":
    main()
