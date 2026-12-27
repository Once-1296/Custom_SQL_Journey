#!/usr/bin/env python3
"""Makes a release's downloads from a release build of MapSQL, into DIST (dist/ by default):

    mapsql-VERSION-OS-ARCH.tar.gz (.zip on Windows)  the shell, the server, the C library (shared
                                                    and static), the headers, and the examples
    mapsql-VERSION-amalgamation.zip   (--sources)   mapsql.cpp + mapsql.h + mapsql.hpp: all of
                                                    MapSQL in one file to compile into a program
    mapsql-VERSION-examples.zip       (--sources)   the example apps and the shop programs

    cmake --preset release -DMAPSQL_BUILD_TESTS=OFF -DMAPSQL_BUILD_BINDINGS=OFF
    cmake --build --preset release
    tools/release/make_bundle.py [--build DIR] [--dist DIR] [--sources]

The languages' packages (pip, npm, cargo, go) are built from the amalgamation instead: see
tools/package/prepare.py and .github/workflows/release.yml. Runs on Linux, macOS and Windows.
"""

import argparse
import hashlib
import pathlib
import platform
import shutil
import subprocess
import sys
import tarfile
import tempfile
import zipfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/package"))
from prepare import mapsql_version  # noqa: E402

SYSTEMS = {"Linux": "linux", "Darwin": "macos", "Windows": "windows"}
MACHINES = {"x86_64": "x86_64", "amd64": "x86_64", "aarch64": "arm64", "arm64": "arm64"}


def platform_name() -> str:
    system = SYSTEMS.get(platform.system(), platform.system().lower())
    machine = MACHINES.get(platform.machine().lower(), platform.machine().lower())
    return f"{system}-{machine}"


def library_files(build: pathlib.Path) -> list[pathlib.Path]:
    """The shared library with the links that name it (libmapsql.so -> .so.2 -> .so.2.2.0, and
    not an older version's file left in the build), and the static and import libraries."""
    names = {
        "Linux": ["libmapsql.so", "libmapsql_core.a"],
        "Darwin": ["libmapsql.dylib", "libmapsql_core.a"],
        "Windows": ["mapsql.dll", "mapsql.lib", "mapsql_core.lib"],
    }[platform.system()]
    files = []
    for name in names:
        file = build / "src" / name
        if not file.exists():
            sys.exit(f"make_bundle.py: {file} isn't there: is it a release build?")
        while True:
            files.append(file)
            if not file.is_symlink():
                break
            file = file.parent / file.readlink()
    return files


def tracked(folder: str) -> list[str]:
    """The files git tracks under `folder` (so nothing a run left behind)."""
    listing = subprocess.run(["git", "ls-files", "-z", folder], cwd=ROOT, check=True,
                             capture_output=True, text=True).stdout
    return [name for name in listing.split("\0") if name]


def readme(version: str, name: str) -> str:
    windows = platform.system() == "Windows"
    library_path = {"Linux": "LD_LIBRARY_PATH", "Darwin": "DYLD_LIBRARY_PATH"}.get(
        platform.system(), "PATH")
    shell = ("    set PATH=%CD%\\bin;%CD%\\lib;%PATH%" if windows
             else f"    export MAPSQL=$PWD {library_path}=$PWD/lib PATH=$PWD/bin:$PATH")
    libraries = {
        "Linux": "libmapsql.so (shared), libmapsql_core.a (static)",
        "Darwin": "libmapsql.dylib (shared), libmapsql_core.a (static)",
        "Windows": "mapsql.dll and mapsql.lib (shared; define MAPSQL_DLL), mapsql_core.lib (static)",
    }[platform.system()]
    return f"""# MapSQL {version} ({name})

A SQL database whose physical storage layout you choose. The guide is at
https://once-1296.github.io/Custom_SQL_Journey/latest/

{shell}
    mapsql shop.db                                   # the shell
    mapsqld shop.db --add-user ada --superuser       # a server's first user (password on stdin)
    mapsqld shop.db                                  # serve it on 127.0.0.1:5480

| Folder | What |
|---|---|
| bin/ | mapsql (the shell), mapsqld (the server) |
| lib/ | {libraries} |
| include/ | mapsql.h (the C API), mapsql.hpp (the C++ wrapper) |
| examples/ | the shop program in six languages, and five apps (examples/apps/README.md) |

The other languages install from their registries, with MapSQL compiled in:

    pip install mapsql                                            # Python
    npm install @once-1296/mapsql                                 # JavaScript (Node, Bun, Deno)
    cargo add mapsql                                              # Rust
    go get github.com/Once-1296/Custom_SQL_Journey/bindings/go/v2   # Go
"""


def archive(folder: pathlib.Path, out: pathlib.Path) -> None:
    if out.suffix == ".zip":
        with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as zipped:
            for file in sorted(folder.rglob("*")):
                zipped.write(file, file.relative_to(folder.parent).as_posix())
    else:
        with tarfile.open(out, "w:gz") as tarred:
            tarred.add(folder, arcname=folder.name)  # symbolic links stay links


def make_bundle(build: pathlib.Path, dist: pathlib.Path, version: str, work: pathlib.Path) -> None:
    name = f"mapsql-{version}-{platform_name()}"
    bundle = work / name
    for folder in ("bin", "lib", "include"):
        (bundle / folder).mkdir(parents=True)
    exe = ".exe" if platform.system() == "Windows" else ""
    for program in (build / "tools/cli" / f"mapsql{exe}", build / "tools/server" / f"mapsqld{exe}"):
        shutil.copy2(program, bundle / "bin")
    for library in library_files(build):
        shutil.copy2(library, bundle / "lib", follow_symlinks=False)
    for header in ("mapsql.h", "mapsql.hpp"):
        shutil.copy2(ROOT / "include" / header, bundle / "include")
    for file in tracked("examples"):
        (bundle / file).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(ROOT / file, bundle / file)
    shutil.copy2(ROOT / "LICENSE.md", bundle)
    shutil.copy2(ROOT / "docs/release-notes.md", bundle / "RELEASE-NOTES.md")
    (bundle / "README.md").write_text(readme(version, platform_name()), encoding="utf-8")
    archive(bundle, dist / (name + (".zip" if platform.system() == "Windows" else ".tar.gz")))


def make_sources(dist: pathlib.Path, version: str, work: pathlib.Path) -> None:
    amalgamation = work / f"mapsql-{version}-amalgamation"
    subprocess.run([sys.executable, str(ROOT / "tools/amalgamate/amalgamate.py"), str(ROOT),
                    str(amalgamation)], check=True)
    shutil.copy2(ROOT / "include/mapsql.hpp", amalgamation)
    shutil.copy2(ROOT / "LICENSE.md", amalgamation)
    archive(amalgamation, dist / f"{amalgamation.name}.zip")
    examples = work / f"mapsql-{version}-examples"
    for file in tracked("examples"):
        target = examples / pathlib.Path(file).relative_to("examples")
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(ROOT / file, target)
    archive(examples, dist / f"{examples.name}.zip")


def write_checksums(dist: pathlib.Path) -> None:
    lines = []
    for file in sorted(dist.iterdir()):
        if file.is_file() and file.name != "SHA256SUMS":
            lines.append(f"{hashlib.sha256(file.read_bytes()).hexdigest()}  {file.name}\n")
    (dist / "SHA256SUMS").write_text("".join(lines), encoding="utf-8")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--build", type=pathlib.Path, default=ROOT / "build/release")
    parser.add_argument("--dist", type=pathlib.Path, default=ROOT / "dist")
    parser.add_argument("--sources", action="store_true",
                        help="also the amalgamation and the examples (once per release)")
    arguments = parser.parse_args()
    version = mapsql_version()
    dist = arguments.dist.resolve()
    dist.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as work:
        make_bundle(arguments.build.resolve(), dist, version, pathlib.Path(work))
        if arguments.sources:
            make_sources(dist, version, pathlib.Path(work))
    write_checksums(dist)
    for file in sorted(dist.iterdir()):
        print(f"{file.stat().st_size:>12,}  {file.name}")


if __name__ == "__main__":
    main()
