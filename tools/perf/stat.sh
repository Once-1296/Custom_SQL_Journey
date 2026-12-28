#!/usr/bin/env bash
# Hardware counters for one mapsql_profile workload's measured loop: instructions, cycles, branch
# and cache misses, on one performance core (user space only).
#
#     tools/perf/stat.sh build/release/tests/mapsql_profile --workload pk [options...]
set -euo pipefail
cpu=${MAPSQL_PERF_CPU:-2}
pmu=""
if [ -e /sys/devices/cpu_core ]; then pmu=cpu_core/; fi # hybrid CPUs count each core type apart
events=""
for e in instructions cycles branch-misses cache-misses L1-dcache-load-misses; do
    if [ -n "$pmu" ]; then events+="${pmu}${e}/u,"; else events+="${e}:u,"; fi
done
fifo=$(mktemp -d)
mkfifo "$fifo/ctl" "$fifo/ack"
trap 'rm -rf "$fifo"' EXIT
PERF_CTL_FIFO="$fifo/ctl" PERF_ACK_FIFO="$fifo/ack" taskset -c "$cpu" \
    perf stat -e "${events%,}" -D -1 --control "fifo:$fifo/ctl,$fifo/ack" -- "$@" 2>&1 |
    grep -v -E '^(Events)'
