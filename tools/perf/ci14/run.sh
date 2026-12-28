#!/bin/bash
# CI's instruction counts (Ubuntu 24.04, GCC 14, Valgrind), reproduced in Docker. They match CI's
# to within 0.1%, where a local build with another GCC can't show what GCC 14 fails to inline (it
# missed Part 4's std::unique_ptr in Status, which GCC 16 inlined).
#
#   tools/perf/ci14/run.sh check REF [PATCH]
#       builds REF (a commit or branch; PATCH, a `git diff` file, applied on top) and runs CI's
#       check against that commit's tests/bench/instructions.json
#   tools/perf/ci14/run.sh diff OLD NEW LAYOUT WORKLOAD ITERATIONS
#       builds both (if not built already) and prints, function by function, where NEW executes
#       more instructions than OLD for one workload (e.g. `diff v3/part_3 v3/part_4 row window 100`)
#
# Builds and logs go to $MAPSQL_CI14_WORK (default /tmp/mapsql-ci14), one folder per REF.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(git -C "$here" rev-parse --show-toplevel)
work=${MAPSQL_CI14_WORK:-/tmp/mapsql-ci14}
mkdir -p "$work"
docker image inspect mapsql-ci14 > /dev/null 2>&1 || docker build -q -t mapsql-ci14 "$here"

in_container() {
    docker run --rm -v "$repo":/repo:ro -v "$work":/work mapsql-ci14 bash -c "$1"
}

# The folder a REF builds in: its commit, so a branch that moves gets a new build.
folder() { git -C "$repo" rev-parse --short "$1"; }

build() { # REF [PATCH]
    local name; name=$(folder "$1")${2:+-patched}
    [ -n "${2:-}" ] && cp "$2" "$work/$name.patch"
    in_container "
        set -e; git config --global --add safe.directory '*'
        if [ ! -x /work/$name/build/release/tests/mapsql_profile ]; then
            rm -rf /work/$name && git clone -q /repo /work/$name && cd /work/$name
            git checkout -q $(git -C "$repo" rev-parse "$1")
            [ -f /work/$name.patch ] && git apply /work/$name.patch
            cmake --preset release -DMAPSQL_BUILD_BINDINGS=OFF -DMAPSQL_BUILD_CLI=OFF > /work/$name.configure.log 2>&1
            cmake --build --preset release --target mapsql_profile > /work/$name.build.log 2>&1
        fi" >&2
    echo "$name"
}

case "${1:-}" in
check)
    name=$(build "$2" "${3:-}")
    in_container "cd /work/$name && python3 tools/perf/instructions.py \
        --profile build/release/tests/mapsql_profile --check tests/bench/instructions.json \
        --json /work/$name.json"
    ;;
diff)
    old=$(build "$2"); new=$(build "$3"); layout=$4; workload=$5; n=$6
    in_container "
        set -e; cd /work
        for b in $old $new; do
            for i in 0 $n; do
                rm -rf /tmp/d && mkdir /tmp/d
                valgrind --tool=cachegrind --cache-sim=no --cachegrind-out-file=cg.\$b.\$i \
                    \$b/build/release/tests/mapsql_profile --engine mapsql --layout $layout \
                    --workload $workload --rows 20000 --iterations \$i --warmup 1 --dir /tmp/d \
                    --fresh 2>&1 | grep 'I *refs' | sed \"s/^/\$b \$i: /\"
            done
            cg_diff --mod-filename='s/\\/work\\/[0-9a-z-]+\\///' cg.\$b.0 cg.\$b.$n > cg.\$b.delta
        done
        cg_diff --mod-filename='s/\\/work\\/[0-9a-z-]+\\///' cg.$old.delta cg.$new.delta > cg.diff
        echo \"(instructions over $n runs, NEW minus OLD)\"
        cg_annotate cg.diff 2>/dev/null | sed -n '/File:function summary/,/Function:file summary/p' | head -40"
    ;;
*)
    sed -n '2,13p' "$0"
    exit 1
    ;;
esac
