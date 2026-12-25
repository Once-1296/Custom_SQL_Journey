#!/usr/bin/env python3
"""Builds MapSQL's amalgamation: every source file of the core library in one mapsql.cpp, with
its headers inlined, plus the public mapsql.h, so a binding can compile MapSQL with one command:

    c++ -std=c++20 -O2 -c mapsql.cpp

Usage: amalgamate.py SOURCE_DIR OUT_DIR. The sources are the ones src/CMakeLists.txt lists, in
that order; each project header is inlined where it is first included.
"""

import pathlib
import re
import sys

INCLUDE = re.compile(r'^\s*#\s*include\s+"([^"]+)"\s*$')


def core_sources(src: pathlib.Path) -> list[pathlib.Path]:
    text = (src / "CMakeLists.txt").read_text()
    block = re.search(r"add_library\(mapsql_objects\s+OBJECT\s+(.*?)\)", text, re.S)
    if block is None:
        sys.exit("amalgamate.py: can't find add_library(mapsql_objects OBJECT ...) in src/CMakeLists.txt")
    return [src / name for name in block.group(1).split() if name.endswith(".cpp")]


def main() -> None:
    if len(sys.argv) != 3:
        sys.exit("usage: amalgamate.py SOURCE_DIR OUT_DIR")
    root = pathlib.Path(sys.argv[1]).resolve()
    out = pathlib.Path(sys.argv[2])
    src = root / "src"
    search = [src, root / "include"]
    inlined: set[pathlib.Path] = set()
    lines: list[str] = []

    def find(name: str, beside: pathlib.Path) -> pathlib.Path | None:
        for directory in [beside, *search]:
            if (directory / name).is_file():
                return (directory / name).resolve()
        return None

    def emit(path: pathlib.Path) -> None:
        lines.append(f"// ----- {path.relative_to(root).as_posix()} -----\n")
        for line in path.read_text(encoding="utf-8").splitlines(keepends=True):
            if line.strip() == "#pragma once":
                continue
            match = INCLUDE.match(line)
            header = find(match.group(1), path.parent) if match else None
            if header is None:
                lines.append(line)
            elif header not in inlined:
                # A header with #pragma once is inlined once; anything else (an X-macro list
                # such as token_kinds.def) wherever it is included.
                if "#pragma once" in header.read_text(encoding="utf-8"):
                    inlined.add(header)
                emit(header)
        lines.append("\n")

    version = (root / "CMakeLists.txt").read_text()
    number = re.search(r"project\(MapSQL\s+VERSION\s+([0-9.]+)", version).group(1)
    lines.append(
        "// The MapSQL amalgamation: the whole library in one file, made by\n"
        "// tools/amalgamate/amalgamate.py. Don't edit it; edit the sources in src/.\n"
        "// Compile as C++20: c++ -std=c++20 -O2 -c mapsql.cpp\n\n"
        "#ifndef MAPSQL_VERSION_STRING\n"
        f'#define MAPSQL_VERSION_STRING "{number}"\n'
        "#endif\n\n")
    for source in core_sources(src):
        emit(source.resolve())
    out.mkdir(parents=True, exist_ok=True)
    (out / "mapsql.cpp").write_text("".join(lines), encoding="utf-8")
    (out / "mapsql.h").write_text((root / "include" / "mapsql.h").read_text(encoding="utf-8"),
                                  encoding="utf-8")


if __name__ == "__main__":
    main()
