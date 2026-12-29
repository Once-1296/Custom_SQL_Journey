#!/usr/bin/env python3
"""The bindings benchmark (Part 9 of v3): each MapSQL binding against its language's usual
embedded store, SQLite, on the same Super User queries and the same files.

    tools/perf/realdata/bindings/run.py WORK [--languages python,javascript,go,rust,cpp]

WORK is the real-data benchmark's (tools/perf/realdata/run.py): it must hold superuser-mapsql.mapsql
and superuser-sqlite.sqlite, loaded, and params/ (made by `run.py query superuser`). The stores:
Python's sqlite3, better-sqlite3 for Node, mattn/go-sqlite3, rusqlite (bundled SQLite) and
SQLite's C API from C++. MapSQL is the release build's (build/release): its staged Python and
Node packages, the Go and Rust bindings linked with libmapsql_core.a, and mapsql.hpp. Writes
WORK/results-bindings.json; a language whose two stores disagree on a query's rows or checksum
is reported.
"""

import argparse
import json
import os
import subprocess
from pathlib import Path

REPO = Path(__file__).resolve().parents[4]
HERE = Path(__file__).resolve().parent
RELEASE = REPO / "build/release"

# (name, the parameter file run.py sampled, one transaction, SQL): lookups by key and by index,
# an aggregate, and updates inside one transaction, so a binding's own cost shows.
QUERIES = [
    ("a user by id", "superuser-a_user_by_id.tsv", "0",
     "SELECT id, displayname, reputation, creationdate FROM users WHERE id = ?"),
    ("a post's comments", "superuser-a_posts_comments.tsv", "0",
     "SELECT id, userid, score, creationdate FROM comments WHERE postid = ? "
     "ORDER BY creationdate, id"),
    ("a user's top posts", "superuser-a_users_top_posts.tsv", "0",
     "SELECT id, posttypeid, score, title FROM posts WHERE owneruserid = ? "
     "ORDER BY score DESC, id LIMIT 20"),
    ("votes by type", None, "0",
     "SELECT votetypeid, count(*) FROM votes GROUP BY votetypeid ORDER BY votetypeid"),
    ("bump a user's views", "superuser-a_user_by_id.tsv", "1",
     "UPDATE users SET views = views + 1 WHERE id = ?"),
]


def build(language, work):
    """The command that runs `language`'s program, built if it needs building."""
    env = dict(os.environ)
    if language == "python":
        env["PYTHONPATH"] = str(RELEASE / "bindings/python/stage")
        return ["python3", str(HERE / "bench.py")], env
    if language == "javascript":
        node = work / "node"
        if not (node / "node_modules/better-sqlite3").exists():
            node.mkdir(exist_ok=True)
            subprocess.run(["npm", "install", "--silent", "--prefix", str(node), "better-sqlite3"],
                           check=True)
        env["MAPSQL_NODE_PACKAGE"] = str(RELEASE / "bindings/node/stage")
        env["BETTER_SQLITE3"] = str(node / "node_modules/better-sqlite3")
        return ["node", str(HERE / "bench.mjs")], env
    if language == "go":
        program = work / "bench-go"
        go_env = {**env, "CPATH": str(REPO / "include"), "LIBRARY_PATH": str(RELEASE / "src"),
                  "CGO_ENABLED": "1", "GOFLAGS": "-buildvcs=false"}
        subprocess.run(["go", "mod", "tidy"], cwd=HERE / "go", env=go_env, check=True)
        subprocess.run(["go", "build", "-tags", "mapsql_static", "-o", str(program), "."],
                       cwd=HERE / "go", env=go_env, check=True)
        return [str(program)], env
    if language == "rust":
        target = work / "rust-target"
        subprocess.run(["cargo", "build", "--quiet", "--release", "--no-default-features",
                        "--features", "static", "--manifest-path", str(HERE / "rust/Cargo.toml")],
                       env={**env, "MAPSQL_LIB_DIR": str(RELEASE / "src"),
                            "CARGO_TARGET_DIR": str(target)}, check=True)
        return [str(target / "release/bindings-bench")], env
    if language == "cpp":
        program = work / "bench-cpp"
        sqlite = work / "sqlite3.o"
        if not sqlite.exists():
            subprocess.run(["gcc", "-O2", "-c", "-o", str(sqlite),
                            str(RELEASE / "_deps/sqlite-src/sqlite3.c")], check=True)
        subprocess.run(["g++", "-O2", "-std=c++20", "-I", str(REPO / "include"), "-I",
                        str(RELEASE / "_deps/sqlite-src"), "-o", str(program),
                        str(HERE / "bench.cpp"), str(sqlite), str(RELEASE / "src/libmapsql_core.a"),
                        "-lpthread", "-ldl", "-lm"], check=True)
        return [str(program)], env
    raise SystemExit(f"no language {language}")


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("work", type=Path)
    parser.add_argument("--languages", default="python,javascript,go,rust,cpp")
    args = parser.parse_args()
    work = args.work.resolve()
    spec = work / "bindings-spec.tsv"
    spec.write_text("".join(
        f"{name}\t{work / 'params' / params if params else '-'}\t{transaction}\t{sql}\n"
        for name, params, transaction, sql in QUERIES))
    stores = {"mapsql": work / "superuser-mapsql.mapsql", "sqlite": work / "superuser-sqlite.sqlite"}
    results = []
    for language in args.languages.split(","):
        command, env = build(language, work)
        answers = {}
        for store, path in stores.items():
            done = subprocess.run([*command, store, str(path), str(spec)], env=env,
                                  capture_output=True, text=True)
            if done.returncode != 0:
                print(f"{language} {store}: failed: {done.stderr.strip()[-400:]}")
                continue
            for line in done.stdout.splitlines():
                name, seconds, rows, checksum = line.split("\t")
                answers[(store, name)] = (int(rows), int(float(checksum)))
                results.append({"language": language, "store": store, "query": name,
                                "seconds": float(seconds), "rows": int(rows)})
                print(f"{language:10} {store:6} {name:22} {float(seconds):9.4f} s  {rows} rows",
                      flush=True)
        for name, *_ in QUERIES:
            if answers.get(("mapsql", name)) != answers.get(("sqlite", name)):
                print(f"{language}: the stores disagree on {name}: "
                      f"{answers.get(('mapsql', name))} against {answers.get(('sqlite', name))}")
    (work / "results-bindings.json").write_text(json.dumps(results, indent=1))


if __name__ == "__main__":
    main()
