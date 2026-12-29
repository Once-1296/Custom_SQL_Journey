"""Builds the MapSQL v3 dashboard's data files from the benchmark and CI results.

    python3 tools/perf/dashboard/make_data.py REPO build/benchdata/parts/ci-instructions.txt OUT_DIR


speed_parts.json   each part's own mapsql_bench, run back to back on one machine, two rounds
                   (build/benchdata/parts/<suite>-<stage>-<round>.json); the better round counts
                   (`rate`), and the worse is kept (`rate_low`) to show how much they differ.
                   Part 7's files are its final build's, run interleaved with Part 6 again
                   (build/benchdata/gate7); the first run's, of an older build, are in
                   build/benchdata/parts/stale-p7. Part 8's are its final build's (with the
                   small wins), run interleaved with Part 7 again (build/benchdata/gate8b).
instructions.json  CI's Cachegrind job (gcc-14): instructions per operation for each part; for a
                   part not pushed yet (7, 8), CI's setup run in Docker (tools/perf/ci14/run.sh).
rivals.json        SQLite, DuckDB and PostgreSQL from the 2.2 baseline run (build/benchdata/
                   baseline), and MapSQL Part 6 with SQLite from the per-part session, so each
                   engine is compared with the SQLite of its own session.
footprint.json     the shared library's size (text + data, from `size`) and a 1M-row database's
                   file size, Part 6 against Part 7.
realdata.json      Part 9's real-data benchmark (tools/perf/realdata/run.py, its results copied
                   to build/benchdata/realdata/): TPC-H at scale factor 10 and Super User's
                   dump, each query's best time in each engine at 1 and 16 cores, or why it
                   didn't finish, with SQLite's time beside it.
bindings.json      Part 9's bindings benchmark (tools/perf/realdata/bindings/run.py): each
                   binding's time against its language's usual SQLite library.
"""
import json
import pathlib
import sys

REPO = pathlib.Path(sys.argv[1])
CI = pathlib.Path(sys.argv[2])  # ci-instructions.txt: "<part> <workload> <instructions>" lines
OUT = pathlib.Path(sys.argv[3])
CODE = pathlib.Path(__file__).read_text()

SUITES = {"main": 1_000_000, "wide": 100_000, "timeseries": 1_000_000}
STAGES = {"p1": "2.2", "p2": "Part 2", "p3": "Part 3", "p4": "Part 4", "p5": "Part 5",
          "p6": "Part 6", "p7": "Part 7", "p8": "Part 8"}
LABELS = {
    "aggregate by group": "Aggregate by group",
    "bulk load (one transaction)": "Bulk load, one transaction",
    "bulk load, batches of 1,000 (MapSQL's batch call)": "Bulk load, batches of 1,000",
    "delete a tenth": "Delete a tenth",
    "filtered aggregate": "Filtered aggregate",
    "insert, a commit each": "Insert, a commit each",
    "insert, one commit for all": "Insert, one commit for all",
    "lookup by primary key": "Lookup by primary key",
    "lookup, no index (scan)": "Lookup, no index",
    "lookup, with an index": "Lookup by index",
    "range of 100 keys": "Range of 100 keys",
    "time window, no index": "Time window, no index",
    "time window, zone map or index": "Time window, indexed",
    "update by key": "Update by key",
    "fetch a whole order": "Fetch a whole order",
    "fetch an order's hot columns": "Fetch an order's hot columns",
    "revenue by region": "Revenue by region",
    "revenue of shipped orders": "Revenue of shipped orders",
    "update an order's status": "Update an order's status",
    "a quarter's events, peak and energy": "A quarter's events, peak and energy",
    "a quarter's report by sensor": "A quarter's report by sensor",
    "average and alarms of a quarter": "Average and alarms of a quarter",
    "average of the last 1%": "Average of the last 1%",
    "ingest, 1,000 events a commit": "Ingest, 1,000 events a commit",
    "ingest, a batch of 1,000 a commit (MapSQL's batch call)": "Ingest, a batch call a commit",
    "retention: delete the oldest tenth": "Retention: delete the oldest tenth",
}
PROFILE = {"pk": "Lookup by primary key", "pk-after-load": "Lookup right after loading",
           "index": "Lookup by index", "range": "Range of 100 keys", "update": "Update by key",
           "prepare": "Prepare a new statement", "group": "Aggregate by group",
           "filter": "Filtered aggregate", "scan": "Lookup, no index",
           "window": "Time window, indexed", "batchload": "Bulk load, batch call",
           "load": "Bulk load, one transaction"}


def runs(path_glob):
    """Each (workload, engine) of the matching files, with its rate in each file."""
    found = {}
    for path in sorted(REPO.glob(path_glob)):
        try:
            results = json.loads(path.read_text())
        except json.JSONDecodeError:
            print(f"make_data.py: skipping {path}, which isn't finished", file=sys.stderr)
            continue
        for m in results:
            found.setdefault((m["workload"], m["engine"], m["unit"], m["rows"]), []).append(m["rate"])
    return found


def order_of(suite):
    seen = []
    for m in json.loads((REPO / f"build/benchdata/baseline/{suite}.json").read_text()):
        if m["workload"] not in seen:
            seen.append(m["workload"])
    return {w: i for i, w in enumerate(seen)}


def meta(inputs):
    return [{"label": "make_data.py", "value": CODE, "type": "code", "lang": "python"}] + [
        {"label": "Input", "value": i} for i in inputs]


speed = []
for suite, scale in SUITES.items():
    order = order_of(suite)
    for stage, stage_label in STAGES.items():
        for (workload, engine, unit, rows), rates in runs(
                f"build/benchdata/parts/{suite}-{stage}-*.json").items():
            if rows != scale:
                continue
            speed.append({"suite": suite, "scale": scale, "order": order[workload],
                          "workload": workload, "label": LABELS[workload], "unit": unit,
                          "layout": engine.removeprefix("MapSQL "), "stage": stage,
                          "stage_label": stage_label, "rate": max(rates), "rate_low": min(rates),
                          "rounds": len(rates)})

instructions = []
order = {}
for line in CI.read_text().split("\n"):
    if not line.strip():
        continue
    part, workload, count = line.split()
    stage = "p6fix" if part == "6fix" else f"p{part}"
    layout, name = workload.split("/")
    order.setdefault(workload, len(order))
    instructions.append({"workload": workload, "layout": layout,
                         "label": f"{PROFILE[name]} · {layout}", "order": order[workload],
                         "stage": stage, "stage_label": "Part 6 fix" if stage == "p6fix"
                         else STAGES[stage], "instructions": int(count)})

rivals = []
for suite, scale in SUITES.items():
    order = order_of(suite)
    sessions = [("2.2 baseline run", f"build/benchdata/baseline/{suite}.json", ("SQLite", "DuckDB",
                                                                               "PostgreSQL")),
                ("Part 6 run", f"build/benchdata/parts/{suite}-p6-*.json", ("MapSQL",)),
                ("Part 6 run", f"build/benchdata/parts/{suite}-sqlite-*.json", ("SQLite",))]
    for session, pattern, families in sessions:
        for (workload, engine, unit, rows), rates in runs(pattern).items():
            family = engine.split(" ")[0]
            if rows != scale or family not in families or "INTEGER key" in engine:
                continue
            cores = "16" if "16 cores" in engine else "1" if "1 core" in engine else ""
            rivals.append({"suite": suite, "scale": scale, "order": order[workload],
                           "workload": workload, "label": LABELS[workload], "unit": unit,
                           "engine": engine, "family": family, "cores": cores,
                           "layout": engine.removeprefix("MapSQL ") if family == "MapSQL" else "",
                           "session": session, "rate": max(rates)})

footprint = [
    {"item": "library", "variant": "part6", "label": "libmapsql.so, Part 6", "bytes": 3039062},
    {"item": "library", "variant": "gc", "label": "libmapsql.so, unused sections dropped",
     "bytes": 2882157},
    {"item": "library", "variant": "embedded", "label": "libmapsql.so, built without the network",
     "bytes": 2671003},
    {"item": "database", "variant": "part6", "label": "1M-row table and its 3 indexes, Part 6",
     "bytes": 204275712},
    {"item": "database", "variant": "keyed",
     "label": "1M-row table and its 3 indexes, row ID stored once", "bytes": 183070720},
]

REAL = REPO / "build/benchdata/realdata"
DATASETS = {"tpch": "TPC-H, scale factor 10", "superuser": "Super User (Stack Exchange)"}
realdata = []
for dataset in DATASETS:
    results = json.loads((REAL / f"results-{dataset}.json").read_text())
    order = {}
    for r in results:
        order.setdefault(r["query"], len(order))
    sqlite = {r["query"]: r["best_seconds"] for r in results
              if r["engine"] == "sqlite" and r["best_seconds"] is not None}
    for r in results:
        error = r["error"] or ""
        realdata.append({
            "dataset": dataset, "dataset_label": DATASETS[dataset], "query": r["query"],
            "order": order[r["query"]], "engine": r["engine"], "cores": r["threads"],
            "seconds": r["best_seconds"], "sqlite_seconds": sqlite.get(r["query"]),
            "executions": r["executions"],
            "failed": None if not error else "timed out" if "timed out" in error
            else "out of range" if "out of range" in error else "error",
            "answer": r["answer"]})

bindings = []
results = json.loads((REAL / "results-bindings.json").read_text())
stores = {(r["language"], r["query"], r["store"]): r["seconds"] for r in results}
order = {}
for r in results:
    order.setdefault(r["query"], len(order))
for (language, query, store), seconds in stores.items():
    if store != "mapsql":
        continue
    sqlite = stores.get((language, query, "sqlite"))
    bindings.append({"language": language, "query": query, "order": order[query],
                     "mapsql_seconds": seconds, "sqlite_seconds": sqlite})

OUT.mkdir(parents=True, exist_ok=True)
for name, rows, inputs in [
        ("speed_parts", speed, ["build/benchdata/parts/{main,wide,timeseries}-p{1..8}-{1,2}.json"]),
        ("instructions", instructions, ["CI job 'Instruction counts (Cachegrind)' of each part",
                                        "Parts 7 and 8: tools/perf/ci14/run.sh check (CI's setup in Docker)"]),
        ("rivals", rivals, ["build/benchdata/baseline/{main,wide,timeseries}.json",
                            "build/benchdata/parts/*-p6-*.json, *-sqlite-*.json"]),
        ("footprint", footprint, ["size build/release/src/libmapsql.so (text + data)",
                                  "du -b of mapsql_profile --workload index --rows 1000000"]),
        ("realdata", realdata, ["build/benchdata/realdata/results-{tpch,superuser}.json"]),
        ("bindings", bindings, ["build/benchdata/realdata/results-bindings.json"])]:
    (OUT / f"{name}.json").write_text(json.dumps({"rows": rows, "meta": meta(inputs)}, indent=1))
    print(name, len(rows))
