#!/usr/bin/env bash
# Makes the release's downloads from a release build (cmake --preset release && cmake --build
# --preset release), into DIST (dist/ by default):
#
#   mapsql-VERSION-linux-x86_64.tar.gz   the shell, the server, the libraries, the headers, the
#                                        Python package and Node addon (built), the Go and Rust
#                                        bindings (source), and every example
#   mapsql-VERSION-amalgamation.zip      mapsql.cpp + mapsql.h + mapsql.hpp: all of MapSQL in one
#                                        file to compile into a program
#   mapsql-VERSION-examples.zip          the example apps and the shop programs
#
#     tools/release/make_bundle.sh [BUILD] [DIST]
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
build=$(cd "${1:-$root/build/release}" && pwd)
dist=$(mkdir -p "${2:-$root/dist}" && cd "${2:-$root/dist}" && pwd)
version=$("$build/tools/cli/mapsql" --version | awk '{print $NF}')
name=mapsql-$version-$(uname -s | tr '[:upper:]' '[:lower:]')-$(uname -m)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p "$dist"

bundle=$work/$name
mkdir -p "$bundle"/{bin,lib,include,python,node,bindings,examples}
cp "$build/tools/cli/mapsql" "$build/tools/server/mapsqld" "$bundle/bin/"
cp -P "$build"/src/libmapsql.so* "$build/src/libmapsql_core.a" "$bundle/lib/"
cp "$root/include/mapsql.h" "$root/include/mapsql.hpp" "$bundle/include/"
cp -r "$build/bindings/python/stage/mapsql" "$bundle/python/"
find "$bundle/python" -name __pycache__ -prune -exec rm -rf {} +
cp "$build/bindings/node/stage/index.js" "$build/bindings/node/stage/mapsql.node" \
   "$root/bindings/node/index.d.ts" "$root/bindings/node/package.json" "$bundle/node/"
cp -r "$root/bindings/go" "$bundle/bindings/go"
rm -f "$bundle/bindings/go/CMakeLists.txt"
mkdir -p "$bundle/bindings/rust"
cp -r "$root/bindings/rust/mapsql" "$root/bindings/rust/mapsql-sys" "$root/bindings/rust/Cargo.toml" \
   "$root/bindings/rust/Cargo.lock" "$bundle/bindings/rust/"
(cd "$root" && git ls-files examples) | while read -r file; do
    mkdir -p "$bundle/$(dirname "$file")"
    cp "$root/$file" "$bundle/$file"
done
cp "$root/LICENSE.md" "$bundle/"
cp "$root/docs/release-notes.md" "$bundle/RELEASE-NOTES.md"
cat > "$bundle/README.md" <<README
# MapSQL $version for $(uname -s) $(uname -m)

A SQL database whose physical storage layout you choose. The guide is at
https://once-1296.github.io/Custom_SQL_Journey/latest/

    export MAPSQL=\$PWD LD_LIBRARY_PATH=\$PWD/lib PATH=\$PWD/bin:\$PATH
    mapsql shop.db                                   # the shell
    mapsqld shop.db --add-user ada --superuser       # a server's first user (password on stdin)
    mapsqld shop.db                                  # serve it on 127.0.0.1:5480

| Folder | What |
|---|---|
| bin/ | mapsql (the shell), mapsqld (the server) |
| lib/ | libmapsql.so (shared), libmapsql_core.a (static) |
| include/ | mapsql.h (the C API), mapsql.hpp (the C++ wrapper) |
| python/ | the Python package: PYTHONPATH=\$MAPSQL/python (CPython $(python3 -c 'import sys; print(f"{sys.version_info[0]}.{sys.version_info[1]}")')) |
| node/ | the Node addon: require('\$MAPSQL/node') |
| bindings/go, bindings/rust | the Go driver and the Rust crates, built against lib/ (see their guides) |
| examples/ | the shop program in six languages, and five apps (examples/apps/README.md) |
README
tar -C "$work" -czf "$dist/$name.tar.gz" "$name"

amalgamation=$work/mapsql-$version-amalgamation
mkdir -p "$amalgamation"
cp "$build/amalgamation/mapsql.cpp" "$root/include/mapsql.h" "$root/include/mapsql.hpp" "$amalgamation/"
(cd "$work" && python3 -m zipfile -c "$dist/mapsql-$version-amalgamation.zip" "$(basename "$amalgamation")")

examples=$work/mapsql-$version-examples
mkdir -p "$examples"
cp -r "$bundle/examples/." "$examples/"
(cd "$work" && python3 -m zipfile -c "$dist/mapsql-$version-examples.zip" "$(basename "$examples")")

(cd "$dist" && sha256sum mapsql-"$version"-* > SHA256SUMS && ls -la)
