#!/usr/bin/env bash
# Builds the documentation site (MkDocs Material), first zipping the example apps and the shop
# programs into docs/downloads/ for the Examples page.
#
#     tools/docs/build_site.sh                 build into site/
#     tools/docs/build_site.sh deploy VERSION  publish VERSION (and alias "latest") to gh-pages
#                                              with mike, leaving the v1 site at the root alone
#
# Needs `pip install mkdocs-material mike`.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
cd "$root"
downloads=docs/downloads
rm -rf "$downloads"
mkdir -p "$downloads"
for app in examples/apps/*/; do
    name=$(basename "$app")
    (cd examples/apps && git ls-files "$name" | zip -q "$root/$downloads/$name.zip" -@)
done
(cd examples && git ls-files c cpp go javascript python rust README.md expected.txt |
     zip -q "$root/$downloads/shop-examples.zip" -@)
if [[ "${1:-}" == deploy ]]; then
    mike deploy --update-aliases "${2:?the version to deploy}" latest
else
    mkdocs build
fi
