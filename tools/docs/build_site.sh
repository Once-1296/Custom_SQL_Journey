#!/usr/bin/env bash
# Builds the documentation site (MkDocs Material), first zipping the example apps and the shop
# programs (as committed) into docs/downloads/ for the Examples page.
#
#     tools/docs/build_site.sh [build [ARGS]]  build into site/ (ARGS go to mkdocs, e.g. --strict)
#     tools/docs/build_site.sh deploy VERSION  publish VERSION (and alias "latest") to gh-pages
#                                              with mike (the root redirects to "latest"; v1 is 1.0)
#
# Needs `pip install mkdocs-material mike`.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
cd "$root"
downloads=docs/downloads
rm -rf "$downloads"
mkdir -p "$downloads"
# The committed files only, as git archive gives them.
for app in examples/apps/*/; do
    name=$(basename "$app")
    git archive --format=zip --prefix="$name/" -o "$downloads/$name.zip" "HEAD:examples/apps/$name"
done
git archive --format=zip --prefix=shop-examples/ -o "$downloads/shop-examples.zip" HEAD:examples \
    c cpp go javascript python rust README.md expected.txt
if [[ "${1:-}" == deploy ]]; then
    # A copy, not a symlink, for "latest": GitHub Pages may not follow symlinks.
    mike deploy --update-aliases --alias-type=copy "${2:?the version to deploy}" latest
else
    mkdocs build "${@:2}"
fi
