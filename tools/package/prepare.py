#!/usr/bin/env python3
"""Gets MapSQL's packages ready to build or pack: puts the amalgamation (tools/amalgamate) and the
licence into each package's folder, which is what its build compiles MapSQL from on a user's
machine, and checks that every package carries MapSQL's version.

    bindings/python/amalgamation/          pip: the wheel and the sdist (scikit-build-core)
    bindings/node/amalgamation/            npm: node-gyp, when no prebuilt addon fits
    bindings/rust/mapsql-sys/amalgamation/ cargo: the `bundled` feature (the cc crate)
    bindings/go/mapsql_amalgamation.cpp    go: cgo (committed only on a release's tag), with
    bindings/go/mapsql.h                   mapsql.h: in the package's own folder, where Go's
                                           build cache sees when they change

Those files and the licence copies are ignored by git.

    tools/package/prepare.py [python|node|rust|go ...]   (all of them by default)
    tools/package/prepare.py --check                     only check the versions
"""

import json
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]

# Where each package lives, and the file that says its version.
PACKAGES = {
    "python": ROOT / "bindings/python",
    "node": ROOT / "bindings/node",
    "rust": ROOT / "bindings/rust/mapsql-sys",
    "go": ROOT / "bindings/go",
}


def mapsql_version() -> str:
    text = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    return re.search(r"project\(MapSQL\s+VERSION\s+([0-9.]+)", text).group(1)


def package_versions() -> dict[str, str]:
    """Each manifest's version (Go's comes from the tag, so it has none)."""
    def toml_version(path: pathlib.Path) -> str:
        return re.search(r'^version\s*=\s*"([^"]+)"', path.read_text(encoding="utf-8"),
                         re.M).group(1)

    rust = ROOT / "bindings/rust"
    sys_dependency = re.search(r'mapsql-sys\s*=\s*\{[^}]*version\s*=\s*"=?([^"]+)"',
                               (rust / "mapsql/Cargo.toml").read_text(encoding="utf-8"))
    return {
        "bindings/python/pyproject.toml": toml_version(ROOT / "bindings/python/pyproject.toml"),
        "bindings/node/package.json":
            json.loads((ROOT / "bindings/node/package.json").read_text(encoding="utf-8"))["version"],
        "bindings/rust/mapsql-sys/Cargo.toml": toml_version(rust / "mapsql-sys/Cargo.toml"),
        "bindings/rust/mapsql/Cargo.toml": toml_version(rust / "mapsql/Cargo.toml"),
        "bindings/rust/mapsql/Cargo.toml (its mapsql-sys)": sys_dependency.group(1),
    }


def check_versions() -> None:
    expected = mapsql_version()
    wrong = {where: found for where, found in package_versions().items() if found != expected}
    if wrong:
        lines = "\n".join(f"  {where}: {found}" for where, found in wrong.items())
        sys.exit(f"prepare.py: MapSQL is {expected} (CMakeLists.txt), but\n{lines}\n"
                 "tools/release/set_version.py changes them all at once")


def amalgamate(out: pathlib.Path) -> None:
    subprocess.run([sys.executable, str(ROOT / "tools/amalgamate/amalgamate.py"), str(ROOT),
                    str(out)], check=True)


def main() -> None:
    arguments = sys.argv[1:]
    check_versions()
    if arguments == ["--check"]:
        return
    unknown = [name for name in arguments if name not in PACKAGES]
    if unknown:
        sys.exit(f"prepare.py: no package {', '.join(unknown)} (there are {', '.join(PACKAGES)})")
    with tempfile.TemporaryDirectory() as work:
        built = pathlib.Path(work)
        amalgamate(built)
        for name in arguments or PACKAGES:
            folder = PACKAGES[name]
            if name == "go":
                target = folder / "mapsql_amalgamation.cpp"
                # cgo compiles every C++ file in the package; the build tags that link a build
                # of MapSQL instead leave this one out.
                target.write_text("//go:build !mapsql_shared && !mapsql_static\n\n" +
                                  (built / "mapsql.cpp").read_text(encoding="utf-8"),
                                  encoding="utf-8")
                shutil.copyfile(built / "mapsql.h", folder / "mapsql.h")
            else:
                target = folder / "amalgamation"
                target.mkdir(exist_ok=True)
                for file in ("mapsql.cpp", "mapsql.h"):
                    shutil.copyfile(built / file, target / file)
            # The safe Rust crate is published too, so it needs the licence as well.
            for licensed in [folder, *([ROOT / "bindings/rust/mapsql"] if name == "rust" else [])]:
                shutil.copyfile(ROOT / "LICENSE.md", licensed / "LICENSE.md")
            print(f"{name}: {target.relative_to(ROOT).as_posix()}")


if __name__ == "__main__":
    main()
