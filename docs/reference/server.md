# The server

`mapsqld` serves one database file to clients on other machines, or in other programs, that
connect with a `mapsql://USER@HOST:PORT` URI (see the [C API](c-api.md)).

> **Warning: traffic is not encrypted.** Logging in never sends the password (see below), but
> every statement and every row crosses the network as plain bytes that anyone on the path can
> read or change. And by default `mapsqld` listens on **every address** of the machine. On a
> network you don't fully trust, start it with `--listen 127.0.0.1` and reach it through an SSH
> tunnel (`ssh -L 5480:localhost:5480 host`) or a VPN.

## Running it

```text
mapsqld FILE --add-user NAME                    add a user, or change their password
mapsqld FILE [--listen ADDRESS] [--port PORT]   serve FILE
mapsqld FILE --password-iterations N            set the rounds for passwords set from now on
mapsqld --version | --help
```

`--add-user` reads the password from standard input (without echo at a terminal), so it never
appears in the shell's history or the process list. `CREATE USER name WITH PASSWORD '...'` in
SQL does the same, on any connection to the database.

`ADDRESS` is `0.0.0.0` (every IPv4 address, the default) or one address, such as `127.0.0.1`
for this machine only. `PORT` is 5480 by default. `mapsqld` runs until it gets Ctrl-C (SIGINT)
or SIGTERM, then closes its connections and flushes the file.

```text
$ mapsqld shop.db --add-user ada
Password:
added the user ada
$ mapsqld shop.db --listen 127.0.0.1
mapsqld 2.0.0-dev serving shop.db on 127.0.0.1:5480 (unencrypted)
```

## Users and logging in

Users live in the database file (the system table `mapsql_users`), so a file carries its users
with it. A server only lets in users that have a password.

Logging in uses SCRAM-SHA-256 (RFC 5802's exchange, with MapSQL's own framing). The server keeps
a salt, an iteration count and two keys derived from each password, never the password itself:

1. The client sends the user name and a random nonce.
2. The server answers with the user's salt, iteration count and a nonce of its own.
3. The client derives the keys from the password (PBKDF2 with 100 000 rounds by default) and sends
   a proof: something only a client that knows the password can compute, valid for these nonces
   only.
4. The server checks the proof and answers with its own signature, which shows the client that
   the server knows the keys too, so it is the real server, not something pretending.

The password never crosses the network, and a captured exchange can't be replayed. A wrong
password, an unknown user and a user without a password all get the same answer, "the user name
or password is wrong". Unknown users even get a made-up challenge that stays the same from try to
try, as a real one does, so the answer doesn't reveal which names exist.

That depends on every user's challenge looking alike, iteration count included. So a database has
**one** count for every password, kept in its file (the system table `mapsql_settings`) and set
when the file is created. `mapsqld FILE --password-iterations N` changes it on purpose, say to
raise it as computers get faster. Each password set after that, by `--add-user` or `ALTER USER`,
gets the new count; users who haven't changed their password keep the old one, and until they do,
their challenges show a count unknown names don't get, so those names can be told apart. The
command says how many users that is:

```text
$ mapsqld shop.db --password-iterations 200000
passwords set from now on get 200000 rounds
2 users keep the old count until their passwords change; until then a server's challenges tell them apart from unknown names
```

The server can't upgrade them by itself: it never sees a password, only keys derived from it.

What the login does *not* protect is everything after it; see the warning above.

## Sessions

Each connection gets a session of its own: variables a script declares, and functions running,
belong to that connection. Tables, views, routines and users belong to the database, so every
connection sees them.

The server handles one request at a time, on one thread; concurrent transactions arrive with
Part 9. A client that stops in the middle of sending a message is dropped after 30 seconds.

Until Part 10, any user that logs in can do anything: privileges (`GRANT`, `REVOKE`) aren't
checked yet.

## Decisions

The user chose, at the start of Part 6: logging in with a challenge (SCRAM) and no encryption,
users stored in the database file, and listening on every address by default.

## Decisions pending review

Made while building Part 6.

| Decision | Alternatives | Why |
|---|---|---|
| The SCRAM exchange is RFC 5802's arithmetic in MapSQL's own binary framing, with no channel binding | RFC 5802's text messages (as PostgreSQL uses) | The wire protocol is binary anyway; the framing signs every field with its length, so nothing can be confused. Without TLS there is no channel to bind |
| Unknown users get a made-up challenge: a stable salt (an HMAC of the name under a per-start secret) and the database's iteration count | Say "no such user" | Names can't be probed |
| One iteration count per database, kept in the file; changing it is a deliberate command, and a user moves to the new count when their password changes (your choice "A+C" after the Part 6 build) | Per-user counts from each open's options; made-up counts drawn from the real users' counts | Different counts would let a challenge tell real users from unknown names. The only gap left is after a deliberate change, and `mapsqld` says how many users it affects |
| Users without a password can't log in to a server | Let them in with an empty password | `CREATE USER x` without a password is for Part 10's privileges, not a way in |
| One thread answers every connection, one request at a time | A thread per connection | Without Part 9's locking, statements must not run at the same time anyway |
| A client that stalls in the middle of a message for 30 seconds is dropped | No timeout; a configurable one | One stalled client would otherwise stop the whole single-threaded server |
| `--listen` takes IPv4 addresses only; clients connect over IPv4 or IPv6 | IPv6 listening too | Keeps the first server simple; `0.0.0.0` covers the usual case |
| A whole result travels in one message, up to 1 GiB | Results in batches | Matches the C API's whole-result step; batching comes with a cursor |
| A connection keeps one session, so its top-level variables last between calls | A new session per request | It's what the embedded connection does, so both modes behave the same |
| `--add-user` changes the password of a user that exists | Refuse, and need a separate `--set-password` | One command for the usual job; it says which it did |
