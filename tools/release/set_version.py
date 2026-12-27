#!/usr/bin/env python3
"""Sets MapSQL's version everywhere it is written: CMakeLists.txt (which the library, the shell
and the amalgamation take it from) and every package's manifest and lock file.

    tools/release/set_version.py 2.2.0

Go's module has no version in a file: its tag (bindings/go/vX.Y.Z) is the version.
"""

import json
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]


def substitute(path: pathlib.Path, pattern: str, replacement: str, count: int = 1) -> None:
    text = path.read_text(encoding="utf-8")
    changed, made = re.subn(pattern, replacement, text, count=count, flags=re.M)
    if made != count:
        sys.exit(f"set_version.py: expected {count} version(s) in {path.relative_to(ROOT)}, "
                 f"found {made}")
    path.write_text(changed, encoding="utf-8")


def main() -> None:
    if len(sys.argv) != 2 or not re.fullmatch(r"\d+\.\d+\.\d+", sys.argv[1]):
        sys.exit("usage: set_version.py MAJOR.MINOR.PATCH")
    version = sys.argv[1]
    substitute(ROOT / "CMakeLists.txt", r"(project\(MapSQL\s+VERSION\s+)[0-9.]+", rf"\g<1>{version}")
    substitute(ROOT / "bindings/python/pyproject.toml", r'^(version\s*=\s*")[^"]+', rf"\g<1>{version}")
    package = ROOT / "bindings/node/package.json"
    manifest = json.loads(package.read_text(encoding="utf-8"))
    manifest["version"] = version
    package.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    rust = ROOT / "bindings/rust"
    for crate in ("mapsql-sys", "mapsql"):
        substitute(rust / crate / "Cargo.toml", r'^(version\s*=\s*")[^"]+', rf"\g<1>{version}")
    substitute(rust / "mapsql/Cargo.toml", r'(mapsql-sys\s*=\s*\{[^}]*version\s*=\s*"=?)[^"]+',
               rf"\g<1>{version}")
    # The lock files that list the crates themselves (the workspace's and the examples').
    for lock in [rust / "Cargo.lock", *ROOT.glob("examples/**/Cargo.lock")]:
        text = lock.read_text(encoding="utf-8")
        text = re.sub(r'(name = "mapsql(?:-sys)?"\nversion = ")[^"]+', rf"\g<1>{version}", text)
        lock.write_text(text, encoding="utf-8")
    print(f"MapSQL {version}: CMakeLists.txt, pyproject.toml, package.json, Cargo.toml, Cargo.lock")


if __name__ == "__main__":
    main()
