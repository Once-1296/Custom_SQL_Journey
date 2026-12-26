#!/usr/bin/env python3
"""Runs one language's shop example (examples/README.md) and checks its output.

    run_example.py --mapsqld PATH --expected FILE --dir DIR --mode embedded|server -- COMMAND...

COMMAND is the example's command line, with {uri} where the database's URI goes. In embedded mode
the URI is a new file in DIR. In server mode the runner makes a database with the user ada, starts
`mapsqld` on a free local port, and passes the password in MAPSQL_PASSWORD, as a real program
would get it. The output must equal the expected file, line for line.
"""

import argparse
import difflib
import os
import pathlib
import re
import subprocess
import sys

PASSWORD = "shop-secret"


def run_example(command: list[str], uri: str, env: dict[str, str]) -> str:
    args = [part.replace("{uri}", uri) for part in command]
    result = subprocess.run(args, capture_output=True, text=True, env=env, timeout=300)
    if result.returncode != 0:
        sys.exit(f"the example failed ({result.returncode}):\n{result.stdout}{result.stderr}")
    return result.stdout


def start_server(mapsqld: str, database: pathlib.Path) -> tuple[subprocess.Popen, int]:
    # Few password rounds, so the login is quick; then the user, then the server.
    subprocess.run([mapsqld, str(database), "--password-iterations", "1000"], check=True,
                   capture_output=True)
    subprocess.run([mapsqld, str(database), "--add-user", "ada", "--superuser"],
                   input=PASSWORD + "\n",
                   text=True, check=True, capture_output=True)
    server = subprocess.Popen(
        [mapsqld, str(database), "--listen", "127.0.0.1", "--port", "0"],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    line = server.stdout.readline()
    match = re.search(r":(\d+) \(encrypted\)", line)
    if match is None:
        server.kill()
        sys.exit(f"mapsqld didn't start: {line}{server.stdout.read()}")
    return server, int(match.group(1))


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--mapsqld", required=True)
    parser.add_argument("--expected", required=True)
    parser.add_argument("--dir", required=True)
    parser.add_argument("--mode", choices=["embedded", "server"], required=True)
    parser.add_argument("command", nargs="+")
    options = parser.parse_args()

    directory = pathlib.Path(options.dir)
    directory.mkdir(parents=True, exist_ok=True)
    database = directory / f"shop_{options.mode}.db"
    database.unlink(missing_ok=True)
    env = dict(os.environ)
    env.pop("MAPSQL_PASSWORD", None)

    if options.mode == "embedded":
        output = run_example(options.command, f"file:{database}", env)
    else:
        server, port = start_server(options.mapsqld, database)
        try:
            env["MAPSQL_PASSWORD"] = PASSWORD
            output = run_example(options.command, f"mapsql://ada@127.0.0.1:{port}", env)
        finally:
            server.terminate()
            server.wait(timeout=30)

    expected = pathlib.Path(options.expected).read_text(encoding="utf-8")
    actual = output.replace("\r\n", "\n")
    if actual != expected:
        diff = difflib.unified_diff(expected.splitlines(keepends=True),
                                    actual.splitlines(keepends=True), "expected", "actual")
        sys.exit("the output differs from the expected output:\n" + "".join(diff))
    print(f"{options.mode}: the output matches")


if __name__ == "__main__":
    main()
