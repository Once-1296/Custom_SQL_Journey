#!/usr/bin/env bash
# Runs every example app at the sizes its RESULTS.md shows, and writes those files again.
#
#     examples/apps/run_all.sh            from the release bundle (MapSQL in ../../lib and so on)
#     MAPSQL_BUILD=build/release examples/apps/run_all.sh     from a source checkout's build
#
# Run it on a real disk (the apps put their files in the current directory), on a quiet machine.
set -euo pipefail
apps=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$apps/../.." && pwd)
if [[ -n "${MAPSQL_BUILD:-}" ]]; then
    build=$(cd "$MAPSQL_BUILD" && pwd)
    lib=$build/src python=$build/bindings/python/stage node=$build/bindings/node/stage
    include=$root/include
else
    lib=$root/lib python=$root/python node=$root/node include=$root/include
fi
export LD_LIBRARY_PATH=$lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
machine="$(uname -sm), $(nproc) threads, $(lscpu 2>/dev/null | sed -n 's/^Model name: *//p' | head -1)"

record() { # record APP TITLE FORMAT COMMAND...: FORMAT is markdown, or text for plain output
    local app=$1 title=$2 format=$3
    shift 3
    echo "== $app" >&2
    local output
    output=$(cd "$apps/$app" && "$@")
    {
        echo "## $title"
        echo
        echo "Measured with \`examples/apps/run_all.sh\` on $(date +%Y-%m-%d): $machine; files on a"
        echo "local NVMe disk. Your numbers will differ; the ratios are what to look at."
        echo
        if [[ $format == text ]]; then
            echo '```text'
            echo "$output"
            echo '```'
        else
            echo "$output"
        fi
    } > "$apps/$app/RESULTS.md"
}

record python-inventory "Python inventory" markdown env PYTHONPATH="$python" python3 load_test.py 2000 20000
record js-analytics "JavaScript analytics" markdown env MAPSQL_NODE="$node" node analytics.js 100000 1000000
record go-orders "Go orders" text env CPATH="$include" LIBRARY_PATH="$lib" go run . -seconds 10
record rust-ledger "Rust ledger" text env MAPSQL_LIB_DIR="$lib" CARGO_TARGET_DIR="${TMPDIR:-/tmp}/mapsql-ledger-target" \
    cargo run --release -q -- 50000 1000
c++ -std=c++20 -O2 "$apps/cpp-bulk-loader/loader.cpp" -I"$include" -L"$lib" -lmapsql \
    -o "$apps/cpp-bulk-loader/loader"
record cpp-bulk-loader "C++ bulk loader" markdown ./loader 1000000
rm -f "$apps/cpp-bulk-loader/loader"
