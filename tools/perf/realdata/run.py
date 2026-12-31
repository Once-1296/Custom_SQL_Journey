#!/usr/bin/env python3
"""The real-data benchmark (Part 9 of v3): a dataset loaded into every engine, then its queries
on each, at one core and at all of them, each engine's answers checked against the others'.

    tools/perf/realdata/run.py load DATASET WORK [--engines ...]
    tools/perf/realdata/run.py query DATASET WORK [--engines ...] [--threads 1,16]
        [--only NAME,...] [--timeout SECONDS]

DATASET is superuser (tools/perf/realdata/superuser.py's tables), tpch (tpch.py's) or social
(social.py's, made from Super User's: a social network's reads and writes; social3 three times
its size, social.py --copies 3). WORK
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


# Writes: the values for each execution, made from SQLite's copy, and what undoes them once the
# timed pass is done. Every row they add is dated 2024-04-08 or later.
def new_posts(db):
    authors = [r[0] for r in db.execute("SELECT DISTINCT author_id FROM posts ORDER BY 1")]
    rng = random.Random(1)
    return [(2_000_000_000 + i, a, f"2024-04-08T00:00:{i % 60:02d}.{i:03d}", f"post {i}", a)
            for i, a in enumerate(rng.sample(authors, 2000))]


def new_likes(db):
    users = [r[0] for r in db.execute("SELECT id FROM users WHERE following > 0 ORDER BY 1")]
    posts = [r[0] for r in db.execute("SELECT id FROM posts WHERE id % 7 = 0 ORDER BY 1")]
    rng = random.Random(2)
    chosen = set()
    while len(chosen) < 2000:
        pair = (rng.choice(users), rng.choice(posts))
        if pair not in chosen and db.execute("SELECT 1 FROM likes WHERE user_id = ? AND "
                                             "post_id = ?", pair).fetchone() is None:
            chosen.add(pair)
    return [(u, p, "2024-04-08T12:00:00.000", p) for u, p in sorted(chosen)]


def new_follows(db):
    users = [r[0] for r in db.execute("SELECT id FROM users WHERE posts > 0 ORDER BY 1")]
    rng = random.Random(3)
    chosen = set()
    while len(chosen) < 2000:
        a, b = rng.choice(users), rng.choice(users)
        if a != b and (a, b) not in chosen and db.execute(
                "SELECT 1 FROM follows WHERE follower_id = ? AND followee_id = ?",
                (a, b)).fetchone() is None:
            chosen.add((a, b))
    return [(a, b, "2024-04-08T12:00:00.000", a, b) for a, b in sorted(chosen)]


def new_comments(db):
    posts = [r for r in db.execute("SELECT id, author_id FROM posts WHERE id % 5 = 0 ORDER BY 1")]
    users = [r[0] for r in db.execute("SELECT id FROM users WHERE posts > 0 ORDER BY 1")]
    rng = random.Random(4)
    out = []
    for i in range(2000):
        post, author = rng.choice(posts)
        user = rng.choice(users)
        out.append((3_000_000_000 + i, post, user, "2024-04-08T13:00:00.000", f"comment {i}",
                    post, 4_000_000_000 + i, author, user, post, "2024-04-08T13:00:00.000"))
    return out


SOCIAL = [
    ("a user's profile",
     "SELECT id, name, reputation, followers, following, posts FROM users WHERE id = ?",
     "SELECT id FROM users", 2000),
    ("a user's home feed",
     "SELECT p.id, p.author_id, p.created, p.body, p.likes FROM follows f "
     "JOIN posts p ON p.author_id = f.followee_id WHERE f.follower_id = ? "
     "ORDER BY p.created DESC, p.id DESC LIMIT 50",
     "SELECT DISTINCT follower_id FROM follows", 500),
    ("a user's timeline",
     "SELECT id, created, body, likes, replies FROM posts WHERE author_id = ? "
     "ORDER BY created DESC, id DESC LIMIT 20",
     "SELECT DISTINCT author_id FROM posts", 2000),
    ("a post's thread",
     "SELECT c.id, c.author_id, u.name, c.created, c.body FROM comments c "
     "JOIN users u ON u.id = c.author_id WHERE c.post_id = ? ORDER BY c.created, c.id",
     "SELECT DISTINCT post_id FROM comments", 2000),
    ("a post's likes, and the viewer's",
     "SELECT p.likes, (SELECT count(*) FROM likes l WHERE l.user_id = ? AND l.post_id = p.id) "
     "FROM posts p WHERE p.id = ?",
     "SELECT user_id, post_id FROM likes WHERE post_id % 10 = 0", 2000),
    ("who liked a post, latest 20",
     "SELECT l.user_id, u.name, l.created FROM likes l JOIN users u ON u.id = l.user_id "
     "WHERE l.post_id = ? ORDER BY l.created DESC, l.user_id LIMIT 20",
     "SELECT DISTINCT post_id FROM likes", 1000),
    ("a user's latest followers",
     "SELECT f.follower_id, u.name FROM follows f JOIN users u ON u.id = f.follower_id "
     "WHERE f.followee_id = ? ORDER BY f.created DESC, f.follower_id LIMIT 20",
     "SELECT DISTINCT followee_id FROM follows", 1000),
    ("unread notifications",
     "SELECT id, kind, actor_id, post_id, created FROM notifications "
     "WHERE user_id = ? AND seen = 0 ORDER BY created DESC, id DESC LIMIT 20",
     "SELECT DISTINCT user_id FROM notifications WHERE seen = 0", 2000),
    ("a tag's latest posts",
     "SELECT t.post_id, p.author_id, p.created, p.body FROM post_tags t "
     "JOIN posts p ON p.id = t.post_id WHERE t.tag = ? "
     "ORDER BY t.created DESC, t.post_id DESC LIMIT 20",
     "SELECT DISTINCT tag FROM post_tags", 500),
    ("who to follow (friends of friends)",
     "SELECT f2.followee_id, count(*) FROM follows f1 "
     "JOIN follows f2 ON f2.follower_id = f1.followee_id "
     "WHERE f1.follower_id = ? AND f2.followee_id <> ? "
     "GROUP BY f2.followee_id ORDER BY count(*) DESC, f2.followee_id LIMIT 10",
     "SELECT follower_id, follower_id FROM (SELECT DISTINCT follower_id FROM follows) AS f", 200),
    ("trending tags this week",
     "SELECT tag, count(*) FROM post_tags WHERE created >= '2024-03-31' "
     "GROUP BY tag ORDER BY count(*) DESC, tag LIMIT 10", None, 1),
    ("trending tags this month",
     "SELECT tag, count(*) FROM post_tags WHERE created >= '2024-03-07' "
     "GROUP BY tag ORDER BY count(*) DESC, tag LIMIT 10", None, 1),
    ("most followed users",
     "SELECT id, name, followers FROM users ORDER BY followers DESC, id LIMIT 20", None, 1),
    ("a new post",
     "INSERT INTO posts (id, author_id, created, body, likes, replies) VALUES (?, ?, ?, ?, 0, 0);"
     "UPDATE users SET posts = posts + 1 WHERE id = ?",
     new_posts, 2000,
     "UPDATE users SET posts = posts - "
     "(SELECT count(*) FROM posts n WHERE "
     "n.author_id = users.id AND n.created >= '2024-04-08') "
     "WHERE id IN (SELECT author_id FROM posts WHERE created >= '2024-04-08');"
     "DELETE FROM posts WHERE created >= '2024-04-08'"),
    ("a like",
     "INSERT INTO likes (user_id, post_id, created) VALUES (?, ?, ?);"
     "UPDATE posts SET likes = likes + 1 WHERE id = ?",
     new_likes, 2000,
     "UPDATE posts SET likes = likes - "
     "(SELECT count(*) FROM likes n WHERE "
     "n.post_id = posts.id AND n.created >= '2024-04-08') "
     "WHERE id IN (SELECT post_id FROM likes WHERE created >= '2024-04-08');"
     "DELETE FROM likes WHERE created >= '2024-04-08'"),
    ("a follow",
     "INSERT INTO follows (follower_id, followee_id, created) VALUES (?, ?, ?);"
     "UPDATE users SET following = following + 1 WHERE id = ?;"
     "UPDATE users SET followers = followers + 1 WHERE id = ?",
     new_follows, 2000,
     "UPDATE users SET following = following - "
     "(SELECT count(*) FROM follows n WHERE "
     "n.follower_id = users.id AND n.created >= '2024-04-08') "
     "WHERE id IN (SELECT follower_id FROM follows WHERE created >= '2024-04-08');"
     "UPDATE users SET followers = followers - "
     "(SELECT count(*) FROM follows n WHERE "
     "n.followee_id = users.id AND n.created >= '2024-04-08') "
     "WHERE id IN (SELECT followee_id FROM follows WHERE created >= '2024-04-08');"
     "DELETE FROM follows WHERE created >= '2024-04-08'"),
    ("a comment and its notification",
     "INSERT INTO comments (id, post_id, author_id, created, body) VALUES (?, ?, ?, ?, ?);"
     "UPDATE posts SET replies = replies + 1 WHERE id = ?;"
     "INSERT INTO notifications (id, user_id, kind, actor_id, post_id, created, seen) "
     "VALUES (?, ?, 'comment', ?, ?, ?, 0)",
     new_comments, 2000,
     "UPDATE posts SET replies = replies - "
     "(SELECT count(*) FROM comments n WHERE "
     "n.post_id = posts.id AND n.created >= '2024-04-08') "
     "WHERE id IN (SELECT post_id FROM comments WHERE created >= '2024-04-08');"
     "DELETE FROM comments WHERE created >= '2024-04-08';"
     "DELETE FROM notifications WHERE created >= '2024-04-08'"),
    ("mark notifications read",
     "UPDATE notifications SET seen = 1 WHERE user_id = ? AND seen = 0",
     "SELECT DISTINCT user_id FROM notifications WHERE seen = 0", 2000,
     "UPDATE notifications SET seen = 0 WHERE created >= '2024-03-01'"),
]


def tpch_queries():
    from tpch import QUERIES  # tools/perf/realdata/tpch.py
    return [(f"Q{n}", sql, None, 1) for n, sql in QUERIES]


def suite(dataset):
    return {"superuser": SUPERUSER, "social": SOCIAL, "social3": SOCIAL}.get(dataset) or tpch_queries()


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
    """`count` rows of `sql`'s values (one per ?, in order), sampled with a fixed seed from
    SQLite's copy; or the rows the function `sql` makes from it (a write's new rows)."""
    path = work / "params" / f"{dataset}-{name.replace(' ', '_').replace(chr(39), '')}.tsv"
    if not path.exists():
        path.parent.mkdir(exist_ok=True)
        connection = sqlite3.connect(work / f"{dataset}-sqlite.sqlite")
        if callable(sql):
            chosen = sql(connection)
        else:
            values = list(connection.execute(sql + " ORDER BY 1"))
            chosen = random.Random(20261229).sample(values, min(count, len(values)))
        connection.close()
        path.write_text("".join("\t".join(str(v) for v in row) + "\n" for row in chosen))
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
    for name, sql, values, count, *undo in queries:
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
                db = database(work, args.dataset, engine, postgres)
                # A write runs once, then is undone (untimed), so every engine and run starts
                # from the same rows.
                result = drive(["--engine", engine, "--db", db, "--threads", str(threads),
                                "--query", str(sql_path),
                                "--repeat", str(1 if undo else args.repeat), *extra], args.timeout)
                if undo:
                    undo_path = sql_dir / f"{sql_path.stem}-undo.sql"
                    undo_path.write_text(undo[0] + "\n")
                    drive(["--engine", engine, "--db", db, "--threads", "1", "--query",
                           str(undo_path), "--repeat", "1"], args.timeout)
                if (engine == "sqlite" or (engine == "duckdb" and reference is None)) and \
                        "error" not in result:
                    reference = {**result, "engine": engine}
                    references[name] = reference
                    kept.write_text(json.dumps(references))
                if "timed out" in result.get("error", ""):
                    timed_out.add(engine)
                verdict = ("reference" if reference is not None and reference.get("engine") ==
                           engine and threads == args.threads[0] else check(result, reference))
                if undo and "error" not in result:
                    verdict = "written"  # engines count a change's rows differently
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
    parser.add_argument("dataset", choices=["superuser", "tpch", "social", "social3"])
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
