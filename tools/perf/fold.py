#!/usr/bin/env python3
"""Summarizes a perf.data file from record.sh: self time by subsystem, the top functions, and
folded stacks (the input of flame graph tools).

    tools/perf/fold.py OUT.data [--top 20] [--folded OUT.folded] [--json OUT.json]

glibc ships without symbols for its internal functions (memcpy's AVX2 variant, malloc's helpers);
their names are recovered from `objdump -d` of the library when it is available.
"""

import argparse
import bisect
import collections
import json
import re
import subprocess
import sys

# Subsystems, first match wins. MapSQL's names come without the mapsql:: prefix.
SUBSYSTEMS = [
    ("allocator", r"^(malloc|cfree|free|_int_malloc|_int_free\w*|malloc_consolidate|unlink_chunk\S*|"
                  r"operator new|operator delete|realloc|calloc|tcache\w*|__libc_malloc\w*|__libc_free|"
                  r"_int_realloc|sqlite3MemMalloc|sqlite3MemFree|sqlite3Malloc|sqlite3_free|"
                  r"sqlite3DbFree|sqlite3DbMallocRaw\w*)$"),
    ("libc memcpy/memcmp/memset", r"^(__mem|mem|__str|str|__wmem)|memc(mp|py)@plt|mem(move|set)@plt"),
    ("page checksums", r"Crc32c|crc32c"),
    ("buffer pool, pager, WAL", r"^(BufferPool|PageGuard|Pager|PageStore|PageFile|Frame|PosixFile|"
                                r"File::|Wal|WriteAheadLog|Checkpoint)|sqlite3Pager|pcache|Pcache|"
                                r"sqlite3Wal|walIndex"),
    ("index search", r"^(BTree|BTreeIndex|HashIndex|ZoneMapIndex|KeyEncod|EncodeKey|AppendKeyPart)|"
                     r"sqlite3Btree|btree|moveToChild|moveToRoot|balance|cellSize|"
                     r"sqlite3VdbeRecordCompare|vdbeRecordCompare"),
    ("table storage, records", r"^(TableStore|RecordFormat|SlottedPage|LoadFixedValue|ColumnPage|"
                               r"RowGroup|Overflow|Record|StoredFieldAt|LocateMiniPage)|"
                               r"sqlite3VdbeSerialGet|sqlite3VdbeRecordUnpack|getCellInfo|"
                               r"btreeParseCell"),
    ("executor, vectors, expressions", r"Operator|^Execut|Evaluat|RunOperators|^Bound|^Aggregate|"
                                       r"^HashJoin|^Sort|^Vector|^DataChunk|^Value|^LogicalType|"
                                       r"SelectTrue|^Changes|^ChangeApplier|^Table::|"
                                       r"sqlite3VdbeExec|sqlite3_step|sqlite3VdbeMem|sqlite3VdbeHalt"),
    ("parser, binder, planner", r"^(Lex|Lexer|Parse|Parser|Green|Syntax|Red|LookupKeyword|Token|"
                                r"Interner|Arena|Binder|QueryBinder|ExpressionBinder|Planner|"
                                r"Optimiz|Logical)|sqlite3RunParser|sqlite3GetToken|yy_|"
                                r"sqlite3Select|sqlite3Where|sqlite3Expr|sqlite3Resolve|sqlite3Code"),
]
SUBSYSTEMS = [(name, re.compile(pattern)) for name, pattern in SUBSYSTEMS]
OTHER = "session, API, std, other"


def subsystem(function):
    for name, pattern in SUBSYSTEMS:
        if pattern.search(function):
            return name
    return OTHER


def simplify(symbol):
    """`mapsql::BTree::LeafFor(std::basic_string_view<...>) const` -> `BTree::LeafFor`."""
    s = symbol.replace("(anonymous namespace)::", "")
    s = re.sub(r"\[clone [^\]]*\]", "", s).replace("operator()", "operator_call")
    previous = None
    while previous != s:
        previous = s
        s = re.sub(r"<[^<>]*>", "", s)
    s = s.split("(")[0]
    s = re.sub(r"^.*\s(?=\S*::)", "", s)  # a return type
    s = re.sub(r"\+0x[0-9a-f]+$", "", s)
    return s.replace("mapsql::", "").replace("operator_call", "operator()").strip() or symbol


class Libc:
    """Names for addresses in an unsymbolized glibc, from objdump's disassembly labels."""

    def __init__(self):
        self.starts, self.names, self.path = [], [], None

    def load(self, path):
        if self.path == path:
            return
        self.path = path
        try:
            text = subprocess.run(["objdump", "-d", path], capture_output=True, text=True).stdout
        except OSError:
            return
        pairs = []
        for line in text.splitlines():
            m = re.match(r"^([0-9a-f]+) <([^>]+)>:", line)
            if m:
                pairs.append((int(m.group(1), 16), re.sub(r"[+@].*", "", m.group(2))))
        pairs.sort()
        self.starts = [a for a, _ in pairs]
        self.names = [n for _, n in pairs]

    def name(self, offset):
        i = bisect.bisect_right(self.starts, offset) - 1
        return self.names[i] if i >= 0 else "libc?"


def samples(path):
    """Yields each sample's stack, leaf first, as simplified function names."""
    perf = subprocess.run(["perf", "script", "-i", path, "-F", "ip,sym,dso", "--no-inline",
                           "--show-mmap-events"], capture_output=True, text=True)
    if perf.returncode != 0:
        sys.exit(f"fold.py: perf script failed:\n{perf.stderr}")
    libc = Libc()
    libc_base = None
    stack = []
    for line in perf.stdout.splitlines():
        if "PERF_RECORD_MMAP" in line:
            m = re.search(r"\[(0x[0-9a-f]+)\((0x[0-9a-f]+)\) @ (0x[0-9a-f]+|0) .*? (\S*libc\.so\S*)$", line)
            if m and libc_base is None:
                libc_base = int(m.group(1), 16) - int(m.group(3), 16)
                libc.load(m.group(4))
            continue
        line = line.strip()
        if not line:
            if stack:
                yield stack
            stack = []
            continue
        m = re.match(r"([0-9a-f]+) (.*) \((.*)\)$", line)
        if not m:
            continue
        ip, symbol, dso = m.groups()
        if "libc.so" in dso and (symbol.startswith("[unknown]") or not symbol):
            stack.append(libc.name(int(ip, 16) - (libc_base or 0)))
        else:
            stack.append(simplify(symbol))
    if stack:
        yield stack


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("data")
    parser.add_argument("--top", type=int, default=20)
    parser.add_argument("--folded", help="write folded stacks (root first) here")
    parser.add_argument("--json", help="write the summary and folded stacks here")
    args = parser.parse_args()

    total = 0
    by_subsystem = collections.Counter()
    by_function = collections.Counter()
    folded = collections.Counter()
    for stack in samples(args.data):
        total += 1
        by_function[stack[0]] += 1
        by_subsystem[subsystem(stack[0])] += 1
        root_first = list(reversed(stack))
        for i, function in enumerate(root_first):  # start at the engine's entry point
            if function.startswith(("mapsql_", "sqlite3_")):
                root_first = root_first[i:]
                break
        folded[";".join(root_first)] += 1
    if total == 0:
        sys.exit("fold.py: no samples")

    print(f"{total} samples\n\nSelf time by subsystem:")
    for name, n in by_subsystem.most_common():
        print(f"  {100 * n / total:6.2f}%  {name}")
    print(f"\nTop {args.top} functions (self time):")
    for name, n in by_function.most_common(args.top):
        print(f"  {100 * n / total:6.2f}%  {name}")
    if args.folded:
        with open(args.folded, "w") as out:
            for stack, n in folded.most_common():
                out.write(f"{stack} {n}\n")
    if args.json:
        with open(args.json, "w") as out:
            json.dump({"samples": total,
                       "subsystems": {k: round(100 * v / total, 2) for k, v in by_subsystem.most_common()},
                       "functions": [[k, round(100 * v / total, 2)] for k, v in by_function.most_common(50)],
                       "folded": folded.most_common()}, out)


if __name__ == "__main__":
    main()
