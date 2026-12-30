#!/usr/bin/env python3
"""The real-data benchmark (Part 9 of v3): a dataset loaded into every engine, then its queries
on each, at one core and at all of them, each engine's answers checked against the others'.

    tools/perf/realdata/run.py load DATASET WORK [--engines ...]
    tools/perf/realdata/run.py query DATASET WORK [--engines ...] [--threads 1,16]
        [--only NAME,...] [--timeout SECONDS]

DATASET is superuser (tools/perf/realdata/superuser.py's tables) or tpch (tpch.py's). WORK
holds DATASET/ (its .tsv, schema.sql and indexes.sql), each engine's database and the results:
WORK/results-DATASET.json, one entry per engine, core count and query. The driver is
mapsql_realbench (the bench preset's build, which has DuckDB and PostgreSQL).

Answers are compared with SQLite's (the reference, since it is what MapSQL's tests compare
with; DuckDB's where SQLite didn't finish, as on a third of TPC-H at scale 10): rows in order, numbers equal to within a millionth of their size (or 1e-6): sums of
DECIMALs are doubles in SQLite and DuckDB, and MapSQL's avg and division of DECIMALs keep 6
digits after the point. A query whose ORDER BY leaves ties is also compared as sorted rows.
Each query's reference rows are kept in WORK/reference-DATASET.json, so that a later run of some
engines alone (--engines mapsql,mapsql-column) is checked against them too.
"""

import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys
import time
from pathlib import Path

DRIVER = Path(os.environ.get("MAPSQL_REALBENCH", Path(__file__).resolve().parents[3] / "build/bench/tests/mapsql_realbench"))
ENGINES = ["mapsql", "mapsql-column", "sqlite", "duckdb", "postgres"]
CORES = os.cpu_count() or 1
PG_PORT = 54331

# (name, SQL, the query whose values the ? take (sampled), how many executions). Lookups run
# with many sampled values; the rest once per pass.
SUPERUSER = [
    ("a user by id",
     "SELECT id, displayname, reputation, creationdate FROM users WHERE id = ?",
     "SELECT id FROM users", 2000),
    ("a user's top posts",
     "SELECT id, posttypeid, score, title FROM posts WHERE owneruserid = ? "
     "ORDER BY score DESC, id LIMIT 20",
     "SELECT DISTINCT owneruserid FROM posts WHERE owneruserid IS NOT NULL", 2000),
    ("a question's answers",
     "SELECT id, score, owneruserid, creationdate FROM posts WHERE parentid = ? "
     "ORDER BY score DESC, id",
     "SELECT id FROM posts WHERE posttypeid = 1 AND answercount > 0", 2000),
    ("a post's comments",
     "SELECT id, userid, score, creationdate FROM comments WHERE postid = ? "
     "ORDER BY creationdate, id",
     "SELECT id FROM posts WHERE commentcount > 0", 2000),
    ("a user's badges",
     "SELECT name, count(*) FROM badges WHERE userid = ? GROUP BY name ORDER BY name",
     "SELECT DISTINCT userid FROM badges", 1000),
    ("a post's votes by type",
     "SELECT votetypeid, count(*) FROM votes WHERE postid = ? GROUP BY votetypeid "
     "ORDER BY votetypeid",
     "SELECT DISTINCT postid FROM votes", 1000),
    ("top tags",
     "SELECT tagname, count FROM tags ORDER BY count DESC, tagname LIMIT 20", None, 1),
    ("top users by reputation",
     "SELECT id, displayname, reputation FROM users ORDER BY reputation DESC, id LIMIT 20",
     None, 1),
    ("questions per year",
     "SELECT substr(creationdate, 1, 4), count(*) FROM posts WHERE posttypeid = 1 "
     "GROUP BY substr(creationdate, 1, 4) ORDER BY 1", None, 1),
    ("unanswered questions",
     "SELECT count(*) FROM posts WHERE posttypeid = 1 AND answercount = 0", None, 1),
    ("votes by type",
     "SELECT votetypeid, count(*) FROM votes GROUP BY votetypeid ORDER BY votetypeid", None, 1),
    ("most common badges",
     "SELECT name, count(*) FROM badges GROUP BY name ORDER BY 2 DESC, name LIMIT 20", None, 1),
    ("top answerers",
     "SELECT u.id, u.displayname, count(*), sum(p.score) FROM posts p "
     "JOIN users u ON u.id = p.owneruserid WHERE p.posttypeid = 2 "
     "GROUP BY u.id, u.displayname ORDER BY 4 DESC, u.id LIMIT 20", None, 1),
    ("self-answered accepted questions",
     "SELECT count(*) FROM posts q JOIN posts a ON a.id = q.acceptedanswerid "
     "WHERE a.owneruserid = q.owneruserid", None, 1),
    ("comments per user, top 20",
     "SELECT userid, count(*) FROM comments WHERE userid IS NOT NULL GROUP BY userid "
     "ORDER BY 2 DESC, userid LIMIT 20", None, 1),
    ("bump a user's views",
     "UPDATE users SET views = views + 1 WHERE id = ?", "SELECT id FROM users", 2000),
]


def tpch_queries():
    from tpch import QUERIES  # tools/perf/realdata/tpch.py
    return [(f"Q{n}", sql, None, 1) for n, sql in QUERIES]


def suite(dataset):
    return SUPERUSER if dataset == "superuser" else tpch_queries()


class Postgres:
    """A cluster on the test bench for the whole run: started if it isn't, never deleted here."""

    def __init__(self, work):
        self.data = work / "postgres"
        self.socket = Path("/tmp") / f"mapsql-realbench-pg-{os.getuid()}"
        self.socket.mkdir(exist_ok=True)
        if not self.data.exists():
            subprocess.run(["initdb", "-D", str(self.data), "-A", "trust", "-U", "bench",
                            "-E", "UTF8", "--locale=C"], check=True, stdout=subprocess.DEVNULL)
        running = subprocess.run(["pg_ctl", "-D", str(self.data), "status"],
                                 stdout=subprocess.DEVNULL).returncode == 0
        if running:  # left by a run that was stopped
            return
        subprocess.run(["pg_ctl", "-D", str(self.data), "-l", str(self.data / "log"), "-w", "-o",
                        f"-k {self.socket} -p {PG_PORT} -c listen_addresses='' "
                        f"-c shared_buffers=4GB -c max_worker_processes={CORES + 4} "
                        f"-c max_parallel_workers={CORES}", "start"],
                       check=True, stdout=subprocess.DEVNULL)

    def conninfo(self, database):
        return f"host={self.socket} port={PG_PORT} user=bench dbname={database}"

    def create(self, database):
        subprocess.run(["psql", "-q", self.conninfo("postgres"), "-c",
                        f"DROP DATABASE IF EXISTS {database}"], check=True)
        subprocess.run(["psql", "-q", self.conninfo("postgres"), "-c",
                        f"CREATE DATABASE {database}"], check=True)

    def stop(self):
        subprocess.run(["pg_ctl", "-D", str(self.data), "-m", "fast", "-w", "stop"],
                       stdout=subprocess.DEVNULL)


def database(work, dataset, engine, postgres):
    if engine == "postgres":
        return postgres.conninfo(dataset)
    suffix = {"mapsql": "mapsql", "mapsql-column": "mapsql", "sqlite": "sqlite",
              "duckdb": "duckdb"}[engine]
    return str(work / f"{dataset}-{engine}.{suffix}")


def drive(arguments, timeout):
    """Runs the driver; its JSON line, or {"error": ...}."""
    try:
        done = subprocess.run([str(DRIVER), *arguments], capture_output=True, text=True,
                              timeout=timeout)
    except subprocess.TimeoutExpired:
        return {"error": f"timed out after {timeout} s"}
    lines = [line for line in done.stdout.splitlines() if line.startswith("{")]
    if not lines:
        return {"error": f"exit {done.returncode}: {done.stderr.strip()[-500:]}"}
    return json.loads(lines[-1])


def load(args, work, postgres):
    results = {}
    for engine in args.engines:
        db = database(work, args.dataset, engine, postgres)
        if engine == "postgres":
            postgres.create(args.dataset)
        else:
            for path in Path(db).parent.glob(Path(db).name + "*"):
                path.unlink()
        print(f"loading {args.dataset} into {engine}", flush=True)
        results[engine] = drive(["--engine", engine, "--db", db, "--threads", str(CORES),
                                 "--load", str(work / args.dataset)], args.timeout)
        print(json.dumps(results[engine]), flush=True)
    out = work / f"load-{args.dataset}.json"
    previous = json.loads(out.read_text()) if out.exists() else {}
    out.write_text(json.dumps({**previous, **results}, indent=1))


def params(work, dataset, name, sql, count):
    """`count` values of `sql`'s first column, sampled with a fixed seed from SQLite's copy."""
    path = work / "params" / f"{dataset}-{name.replace(' ', '_').replace(chr(39), '')}.tsv"
    if not path.exists():
        path.parent.mkdir(exist_ok=True)
        connection = sqlite3.connect(work / f"{dataset}-sqlite.sqlite")
        values = [row[0] for row in connection.execute(sql + " ORDER BY 1")]
        connection.close()
        chosen = random.Random(20261229).sample(values, min(count, len(values)))
        # A statement with two ? (none yet) would take the value twice.
        path.write_text("".join(f"{value}\n" for value in chosen))
    return path


def same(a, b):
    if isinstance(a, (int, float)) and isinstance(b, (int, float)):
        return a == b or abs(a - b) <= 1e-6 * max(abs(a), abs(b), 1.0)
    return a == b


def agree(rows, reference):
    if len(rows) != len(reference):
        return False
    return all(len(r) == len(s) and all(same(x, y) for x, y in zip(r, s))
               for r, s in zip(rows, reference))


def key(row):
    return [(0, "") if v is None else (1, round(v, 6)) if isinstance(v, (int, float))
            else (2, v) for v in row]


def check(result, reference):
    if "error" in result or reference is None or "error" in reference:
        return None
    if result["row_count"] != reference["row_count"]:
        return "different row counts"
    if agree(result["rows"], reference["rows"]):
        return "same"
    if agree(sorted(result["rows"], key=key), sorted(reference["rows"], key=key)):
        return "same rows, another order"
    return "different rows"


def query(args, work, postgres):
    out = work / f"results-{args.dataset}.json"
    results = json.loads(out.read_text()) if out.exists() else []
    kept = work / f"reference-{args.dataset}.json"
    references = json.loads(kept.read_text()) if kept.exists() else {}
    queries = [q for q in suite(args.dataset) if not args.only or q[0] in args.only]
    sql_dir = work / "sql"
    sql_dir.mkdir(exist_ok=True)
    for name, sql, values, count in queries:
        sql_path = sql_dir / f"{args.dataset}-{name.replace(' ', '_').replace(chr(39), '')}.sql"
        sql_path.write_text(sql + "\n")
        extra = [] if values is None else ["--params", str(params(work, args.dataset, name,
                                                                   values, count))]
        reference = references.get(name)
        timed_out = set()
        for threads in args.threads:
            for engine in args.engines:
                # SQLite runs on one core however many there are; an engine that ran out of time
                # on one core isn't tried on more.
                if (engine == "sqlite" and threads != args.threads[0]) or engine in timed_out:
                    continue
                started = time.time()
                result = drive(["--engine", engine, "--db",
                                database(work, args.dataset, engine, postgres),
                                "--threads", str(threads), "--query", str(sql_path),
                                "--repeat", str(args.repeat), *extra], args.timeout)
                if (engine == "sqlite" or (engine == "duckdb" and reference is None)) and \
                        "error" not in result:
                    reference = {**result, "engine": engine}
                    references[name] = reference
                    kept.write_text(json.dumps(references))
                if "timed out" in result.get("error", ""):
                    timed_out.add(engine)
                verdict = ("reference" if reference is not None and reference.get("engine") ==
                           engine and threads == args.threads[0] else check(result, reference))
                best = min(result["times"]) if "times" in result else None
                entry = {"dataset": args.dataset, "query": name, "engine": engine,
                         "threads": threads, "best_seconds": best,
                         "times": result.get("times"), "executions": result.get("executions"),
                         "row_count": result.get("row_count"), "answer": verdict,
                         "error": result.get("error")}
                results = [r for r in results if (r["dataset"], r["query"], r["engine"],
                                                  r["threads"]) != (args.dataset, name, engine,
                                                                    threads)]
                results.append(entry)
                shown = f"{best:.4f} s" if best is not None else entry["error"]
                print(f"{name:34} {engine:14} {threads:2} cores  {shown}  {verdict or ''}"
                      f"  ({time.time() - started:.0f} s)", flush=True)
                out.write_text(json.dumps(results, indent=1))


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("action", choices=["load", "query"])
    parser.add_argument("dataset", choices=["superuser", "tpch"])
    parser.add_argument("work", type=Path)
    parser.add_argument("--engines", default=",".join(ENGINES))
    parser.add_argument("--threads", default=f"1,{CORES}")
    parser.add_argument("--only", default="")
    parser.add_argument("--repeat", type=int, default=3)
    parser.add_argument("--timeout", type=int, default=1800)
    args = parser.parse_args()
    args.engines = args.engines.split(",")
    args.threads = [int(t) for t in args.threads.split(",")]
    args.only = [q for q in args.only.split(",") if q]
    # SQLite first: it is the reference (then DuckDB), and its copy gives the sampled values.
    args.engines.sort(key=lambda e: (e != "sqlite", e != "duckdb"))
    sys.path.insert(0, str(Path(__file__).parent))
    work = args.work.resolve()
    postgres = Postgres(work) if "postgres" in args.engines else None
    try:
        (load if args.action == "load" else query)(args, work, postgres)
    finally:
        if postgres:
            postgres.stop()


if __name__ == "__main__":
    main()
