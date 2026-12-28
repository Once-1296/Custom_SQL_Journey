#!/bin/bash
# Runs several builds' mapsql_bench back to back, interleaved, for a fair comparison of versions:
# each round runs every stage once (main and time series at 1M rows, wide at 100k), so drift in
# the machine's state spreads over all of them. The better of the rounds is what to compare, and
# a workload whose rounds differ by more than ~30% is noise (see docs/internals/profiling.md).
#
#   tools/perf/bench_stages.sh OUT_DIR ROUNDS NAME=PATH/TO/mapsql_bench ...
#
# writes OUT_DIR/<suite>-<NAME>-<round>.json (and .md). A NAME of `sqlite` runs SQLite through
# that binary's driver instead of MapSQL's layouts. The databases go in OUT_DIR/run/<NAME>, so put
# OUT_DIR on a real disk, not tmpfs (fsync is free there). Check each binary is what its name
# says first (`ls -l`, `strings | grep`): v3's builds all say 2.2.0.
set -euo pipefail
out=$1; rounds=$2; shift 2
mkdir -p "$out"
for round in $(seq 1 "$rounds"); do
    for stage in "$@"; do
        name=${stage%%=*}; bench=${stage#*=}
        if [ "$name" = sqlite ]; then main=sqlite wide=sqlite series=sqlite
        else main=row,column,pax wide=row,column,hybrid series=row,column; fi
        dir="$out/run/$name"; mkdir -p "$dir"
        start=$(date +%s)
        "$bench" --suite main --scales 1000000 --engines "$main" --dir "$dir" \
            --json "$out/main-$name-$round.json" > "$out/main-$name-$round.md" 2>&1
        "$bench" --suite wide --scales 100000 --engines "$wide" --dir "$dir" \
            --json "$out/wide-$name-$round.json" > "$out/wide-$name-$round.md" 2>&1
        "$bench" --suite timeseries --scales 1000000 --engines "$series" --dir "$dir" \
            --json "$out/timeseries-$name-$round.json" > "$out/timeseries-$name-$round.md" 2>&1
        rm -rf "$dir"
        echo "round $round $name: $(($(date +%s) - start))s"
    done
done
