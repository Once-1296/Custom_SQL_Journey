#!/usr/bin/env python3
"""Markdown tables of the real-data benchmark's results, for docs/results/.

    tools/perf/realdata/report.py WORK DATASET

reads WORK/results-DATASET.json (tools/perf/realdata/run.py's output) and prints, for each core
count, a table with one row per query: each engine's best time per execution, MapSQL's better
layout against the fastest rival, and whether every engine's answer agreed. "Fastest" counts
SQLite, DuckDB and PostgreSQL; a query an engine didn't finish shows its error in short.
"""

import argparse
import json
from pathlib import Path

ENGINES = ["mapsql", "mapsql-column", "sqlite", "postgres", "duckdb"]
NAMES = {"mapsql": "MapSQL row", "mapsql-column": "MapSQL column", "sqlite": "SQLite",
         "postgres": "PostgreSQL", "duckdb": "DuckDB"}
RIVALS = ["sqlite", "postgres", "duckdb"]


def per_execution(entry):
    if entry is None or entry.get("best_seconds") is None:
        return None
    return entry["best_seconds"] / max(1, entry.get("executions") or 1)


def shown(seconds, entry):
    if seconds is None:
        error = (entry or {}).get("error") or "-"
        return "timed out" if "timed out" in error else ("error" if entry else "-")
    if seconds >= 1:
        return f"{seconds:.2f} s"
    if seconds >= 1e-3:
        return f"{seconds * 1e3:.1f} ms"
    if seconds >= 1e-5:
        return f"{seconds * 1e6:.0f} µs"
    return f"{seconds * 1e6:.1f} µs"


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("work", type=Path)
    parser.add_argument("dataset")
    args = parser.parse_args()
    results = json.loads((args.work / f"results-{args.dataset}.json").read_text())
    queries = list(dict.fromkeys(r["query"] for r in results))
    threads = sorted({r["threads"] for r in results})
    for count in threads:
        engines = [e for e in ENGINES if any(r["engine"] == e and r["threads"] == count
                                             for r in results)]
        print(f"**{count} core{'s' if count > 1 else ''}** (time per execution, best of the runs)\n")
        print("| Query | " + " | ".join(NAMES[e] for e in engines) +
              " | MapSQL vs fastest rival | Answers |")
        print("|---|" + "---:|" * len(engines) + "---:|---|")
        wins = total = 0
        for query in queries:
            row = {r["engine"]: r for r in results
                   if r["query"] == query and r["threads"] == count}
            if not row:
                continue
            times = {e: per_execution(row.get(e)) for e in engines}
            ours = [times[e] for e in ("mapsql", "mapsql-column") if times.get(e) is not None]
            theirs = [times[e] for e in RIVALS if times.get(e) is not None]
            ratio = ""
            if ours and theirs:
                total += 1
                r = min(theirs) / min(ours)
                wins += r >= 1
                ratio = f"**{r:.2f}x faster**" if r >= 1 else f"{1 / r:.2f}x slower"
            answers = {(row[e].get("answer") or "") for e in engines if e in row}
            bad = sorted(a for a in answers if a.startswith("different"))
            agreed = "differ: " + ", ".join(bad) if bad else "same"
            if all((row[e].get("answer") == "written") for e in engines if e in row):
                agreed = "(a write)"
            print(f"| {query} | " + " | ".join(shown(times[e], row.get(e)) for e in engines) +
                  f" | {ratio} | {agreed} |")
        print(f"\nMapSQL fastest on {wins} of {total} queries at {count} "
              f"core{'s' if count > 1 else ''}.\n")


if __name__ == "__main__":
    main()
