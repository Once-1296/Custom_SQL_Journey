#!/usr/bin/env bash
# Checks formatting, then builds and tests MapSQL in four configurations, printing a summary line
# for each: Debug with warnings as errors, ASan + UBSan with GCC and with Clang, and Release.
# Run it before every commit. Pass configuration names to run only those, e.g.
#   tools/verify.sh dev asan
# Logs land in build/<name>.{configure,build,test}.log.
cd "$(dirname "$0")/.." || exit 1

issues=$(git ls-files -co --exclude-standard -- '*.h' '*.cpp' | xargs clang-format --dry-run 2>&1 |
         grep -c 'warning:')
echo "clang-format: $issues formatting issue(s)"

run() { # name, configure arguments...
    local name=$1
    shift
    local dir=build/$name
    if ! cmake "$@" -B "$dir" >"$dir.configure.log" 2>&1; then
        echo "$name: CONFIGURE FAILED"
        tail -20 "$dir.configure.log"
        return
    fi
    if ! cmake --build "$dir" >"$dir.build.log" 2>&1; then
        echo "$name: BUILD FAILED"
        grep -E 'error' "$dir.build.log" | head -20
        return
    fi
    local warnings tests
    warnings=$(grep -c 'warning:' "$dir.build.log")
    tests=$(ctest --test-dir "$dir" --output-on-failure 2>&1 | tee "$dir.test.log" |
            grep -E 'tests passed|tests failed')
    echo "$name: $warnings warning(s); $tests"
    grep -E '\((Failed|Subprocess aborted|Timeout|SEGFAULT)\)' "$dir.test.log" | head -20
}

mkdir -p build
configs=("$@")
[ ${#configs[@]} -eq 0 ] && configs=(dev asan asan-clang release)
for config in "${configs[@]}"; do
    case $config in
    dev) run dev --preset dev ;;
    asan) run asan --preset asan ;;
    asan-clang) run asan-clang --preset asan -DCMAKE_CXX_COMPILER=clang++ ;;
    release) run release --preset release ;;
    *) echo "unknown configuration $config (use dev, asan, asan-clang or release)" ;;
    esac
done
