#!/usr/bin/env bash
# Samples one mapsql_profile workload with perf: user-space cycles on one performance core, call
# stacks through frame pointers (build with the prof preset), the measured loop only.
#
#     tools/perf/record.sh OUT.data build/prof/tests/mapsql_profile --workload pk [options...]
#
# Then: tools/perf/fold.py OUT.data, or perf report -i OUT.data.
set -euo pipefail
out=$1; shift
cpu=${MAPSQL_PERF_CPU:-2}
event=${MAPSQL_PERF_EVENT:-cycles:u}
if [ -e /sys/devices/cpu_core ]; then event=${MAPSQL_PERF_EVENT:-cpu_core/cycles/u}; fi # hybrid CPUs
fifo=$(mktemp -d)
mkfifo "$fifo/ctl" "$fifo/ack"
trap 'rm -rf "$fifo"' EXIT
PERF_CTL_FIFO="$fifo/ctl" PERF_ACK_FIFO="$fifo/ack" taskset -c "$cpu" \
    perf record -e "$event" -F "${MAPSQL_PERF_FREQUENCY:-4999}" --call-graph fp --user-callchains \
    -D -1 --control "fifo:$fifo/ctl,$fifo/ack" -o "$out" -- "$@" 2>&1 | grep -v -E '^(Events|\[ perf)'
