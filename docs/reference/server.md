# The server

`mapsqld` serves one database file to clients on other machines, or in other programs, that
connect with a `mapsql://USER@HOST:PORT` URI (see the [C API](c-api.md)).

Traffic is encrypted, and logging in never sends the password. A client that pins the server's
key (below) knows it reaches this server and no other.

## Running it

```text
mapsqld FILE --add-user NAME [--superuser]      add a user, or change their password
mapsqld FILE [--listen ADDRESS] [--port PORT] [--statement-timeout MS]
                                                serve FILE
mapsqld FILE --password-iterations N            set the rounds for passwords set from now on
mapsqld FILE --show-key                         print the server's key
mapsqld --version | --help
```

`--add-user` reads the password from standard input (without echo at a terminal), so it never
appears in the shell's history or the process list. With `--superuser` the user becomes a
superuser (an existing user otherwise keeps what they were). `CREATE USER name WITH PASSWORD
'...'` in SQL does the same, on a connection as a superuser.

`ADDRESS` is `127.0.0.1` (this machine only, the default), `0.0.0.0` (every IPv4 address of the
machine), or one of its addresses. So a server is reachable from elsewhere only when you say so.
`PORT` is 5480 by default. `mapsqld` runs until it gets Ctrl-C (SIGINT) or SIGTERM, then closes
its connections and flushes the file.

```text
$ mapsqld shop.db --add-user ada --superuser
Password:
added the user ada, a superuser
$ mapsqld shop.db --listen 0.0.0.0
mapsqld 2.1.0 serving shop.db on 0.0.0.0:5480 (encrypted)
server key: 3e5c…(64 hexadecimal digits)…9a01
```

## Keeping the file safe

The database file holds everything the server protects: the rows, each user's salt and the two
keys derived from their password, and the server's long-term key. Someone who can read the file
can try to guess passwords from those keys offline, log in to clients as if they were the server,
or simply open the file and read every table. So:

- MapSQL creates new database files readable and writable by their owner only (`0600` on Linux
  and macOS). On Windows a new file gets the permissions of its folder: keep it in a folder only
  the server's account can read.
- `mapsqld` warns when it serves a file that other users of the machine can read or change, and
  says how to fix it (`chmod 600 FILE`). Files made before Part 7's security fixes were created
  `0644` (readable by everyone), so check older ones.
- Backups and copies of the file need the same care.

**In this process (embedded), there is no login at all**: whoever can open the file has all of
it, by design. Users, passwords and Part 10's privileges protect a database only behind a
server. To keep a file private, rely on the operating system's file permissions, or keep it on
an encrypted disk.

## Passwords in SQL

`CREATE USER ada WITH PASSWORD '...'` and `ALTER USER ... WITH PASSWORD '...'` carry the
password in the statement's text. Over a server connection that text is encrypted, and MapSQL
keeps no log of statements, but the text can still end up where you typed it: a script file, an
application's own logs, or your shell's history when you run `mapsql shop.db -c "CREATE USER
..."` (the `mapsql` shell itself keeps no history). Prefer `mapsqld FILE --add-user NAME`, which
reads the password from standard input without echoing it.

## Encryption and the server's key

Every connection starts with a handshake that gives both sides keys nobody watching can learn
([the wire protocol](../internals/protocol.md) has the details): after it, every statement and
every row travels encrypted, and a changed, dropped or replayed message ends the connection. The
keys are new for every connection and thrown away after it, so recording traffic today and
stealing the server's key later doesn't decrypt it.

The server also has a **long-term key**, made the first time it serves a file and kept in the
file, so it stays the same across restarts. `mapsqld` prints its public half when it starts, and
`mapsqld FILE --show-key` prints it any time. A client that names it in the URI refuses any server
that doesn't have it:

```text
mapsql://ada@db.example.com:5480?server_key=3e5c…9a01
```

Without it, the connection is still encrypted, and the login still protects it: it signs the
handshake, so someone in the middle can neither log in with what the client sends nor answer the
way the real server would, and the client stops before sending any statement. But such a fake
server does get a proof it can try to guess the password from, offline. Pinning the key closes
that gap: give clients the key the way you give them the address, through a channel you trust.

## Limits

One client, or many, can't take the server down; these limits are fixed for `mapsqld` but the
last (tests change them through `Server::Options`):

| Limit | Value |
|---|---|
| Connections | 64 at once; more get "the server has as many connections as it takes (64); try again later" |
| Connections logging in from one address | 8 at once; more get "too many connections from ADDRESS are logging in at once; try again later" |
| Time to log in | 10 seconds from connecting; then the connection closes |
| A message before logging in | 64 KiB; a larger one closes the connection as soon as its header arrives |
| A message after logging in | 1 GiB |
| Failed logins from one address | the first 3 are answered at once; then each answer waits 1 second, then 2, 4, 8, … up to 30 seconds. They are forgotten after 15 minutes without a failure |
| A statement's time | 60 seconds (`--statement-timeout MS`, 0 for none); a statement that runs longer fails with `MAPSQL_INTERRUPTED`, and the connection goes on. The server runs one request at a time, so without it a statement that never ends (an endless `WHILE`) would stall every client |

The server never waits for one client: its sockets don't block, and it keeps what each
connection has sent so far until a whole message is in. A client that stops in the middle of a
message holds up only itself, until the login time runs out or, after logging in, it closes.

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

The login also signs the encrypted connection's handshake (SCRAM's *channel binding*), so a
proof only works on the connection it was made for.

Unknown users' made-up challenges derive from a secret kept in the file, so they stay the same
across restarts, as real users' do; and the server checks their proofs the way it checks real
ones, so the answer takes as long.

## Sessions

Each connection gets a session of its own: variables a script declares, and functions running,
belong to that connection. Tables, views, routines and users belong to the database, so every
connection sees them.

The server handles one request at a time, on one thread. Each connection has a connection of its
own to the database, so its transactions are its own: other clients see its changes only once it
commits, a client in the middle of a transaction keeps reading its snapshot, and only one client
at a time may write (another gets `Busy` and can retry). A statement that runs long holds up the
others until it finishes.

## Group commit

A commit is durable once its log frames are synced to the disk (`fdatasync`), and that sync is
most of what a one-row commit costs. With many clients, the server shares it: each round of its
loop handles the request that has arrived on every connection, their commits skip their syncs,
one sync then covers them all, and only after it do the answers go out. Nobody sees a commit
before it is on the disk: not its client (whose answer waits for the sync), nor any other client
(their answers wait too), nor a connection in the same process (a snapshot taken without group
commit syncs the log first).

If that sync fails, the connections with answers waiting are closed without them, since the
answers may describe commits that are lost, and the database stops, as it does after any failed
sync, until it is opened again.

With one client there is nothing to share, and each commit costs a sync, as before. Measured with
`mapsql_server_bench` (synced commits of one row each, a second, in all;
[benchmarks](../results/benchmarks.md#through-a-server)):

| Clients | Group commit | A sync per commit | SQLite, a thread per client |
|---:|---:|---:|---:|
| 1 | 1.4 k | 1.4 k | 729 |
| 4 | 1.8 k | 1.0 k | 667 |
| 16 | 4.8 k | 1.1 k | 600 |

When a user is dropped, their connections close at their next statement ("the user ada no
longer exists").

A connection runs as the user who logged in. Only a **superuser** may create or drop users,
change another user's password, or make or unmake a superuser; anyone may change their own
password (`ALTER USER me WITH PASSWORD '...'`). Make the first superuser with `mapsqld FILE
--add-user NAME --superuser`. Users in a file from before superusers existed (Part 7) are not
superusers until one is made this way.

Everyone else gets what they are granted: a new user can log in but read and change nothing until
a superuser grants it privileges (`GRANT SELECT ON orders TO ada`, `GRANT CREATE ON DATABASE TO
ada` to let it make tables, which it then owns), directly or through roles. The statements chapter
("Users, roles and privileges") has the rules.

## Decisions

The user chose, at the start of Part 6: logging in with a challenge (SCRAM), users stored in the
database file, and listening on every address by default. On 2026-12-25 they asked for the
security list's issues 1 to 7 to be fixed, which made the default `127.0.0.1` (issue 2), and chose encryption
written in MapSQL itself, Noise-style (X25519 and ChaCha20-Poly1305 with the Noise NX handshake,
SCRAM bound to it, and a long-term server key clients can pin), over TLS through OpenSSL, which
would have been the core library's first dependency. They also chose a superuser flag now
(only superusers manage other users), with table privileges left for Part 10.

## Later decisions

Reviewed and accepted on 2026-12-26.

Made while building Part 6.

| Decision | Alternatives | Why |
|---|---|---|
| The SCRAM exchange is RFC 5802's arithmetic in MapSQL's own binary framing, binding the Noise handshake hash | RFC 5802's text messages (as PostgreSQL uses) | The wire protocol is binary anyway; the framing signs every field with its length, so nothing can be confused |
| Unknown users get a made-up challenge: a stable salt (an HMAC of the name under a secret kept in the file) and the database's iteration count, and their proofs are checked against made-up keys | Say "no such user"; a secret made at each start | Names can't be probed, not even by watching across restarts or timing the answer |
| The server's long-term key and the login secret live in `mapsql_settings`, made the first time a server starts | A key file next to the database; a new key per start | The file is self-contained, as with users; a key per start would make pinning useless |
| Pinning the server key is optional, through the URI's `server_key` | Required; trust on first use (a known-hosts file) | Encryption and channel binding protect every connection anyway; pinning only closes the offline guessing gap, and a known-hosts file would make the library write files |
| The handshake has no payloads; the version goes in the clear frame and in the prologue | Negotiate versions inside the handshake | One version at a time is enough; a mismatch gets a clear error |

## Decisions pending review (Part 13)

| Decision | Alternatives | Why |
|---|---|---|
| Group commit by rounds of the server's loop: the round's commits skip their syncs, one sync covers them, then every answer of the round goes out | A commit thread; waiting a few milliseconds to gather commits (PostgreSQL's `commit_delay`) | The server is one thread already: a round gathers whatever is concurrent at no cost, and adds no wait for a lone client |
| Every answer of a round waits for the sync, not only the answers to commits | Holding only the committing clients' answers | A reader in the same round may have read the unsynced commit; holding everything means no client ever sees a commit before it is durable |
| A failed group sync closes the connections whose answers wait, and stops the database | Sending them errors | Their answers are already encrypted in order on the connection; and a failed sync is a stopped database anyway, as for one commit |
| A connection in the same process that doesn't group syncs the log before its snapshot | Letting it read unsynced commits | Embedded code must never act on a commit a crash could take back |
| Group commit is on by default (`Server::Options::group_commit`) | Off by default; a `mapsqld` flag | It changes no result and no guarantee, only how many syncs |
| The Batch message is announced by a flag in Welcome, in protocol 2 | Protocol version 3 | A 2.2 client still talks to a 2.1 server (falling back to a statement per row), and a 2.1 client to a 2.2 server |
| A batch is sent in messages of about 16 MiB, inside a savepoint when it needs more than one | One message of any size (up to the 1 GiB frame limit) | Neither side holds a huge message; the savepoint keeps the batch all or nothing |
| Records are 2-byte lengths and Noise transport messages, with no associated data | TLS-style record headers | Noise's own limit (65535) and framing; a changed length makes the record fail to decrypt |
| One iteration count per database, kept in the file; changing it is a deliberate command, and a user moves to the new count when their password changes (your choice "A+C" after the Part 6 build) | Per-user counts from each open's options; made-up counts drawn from the real users' counts | Different counts would let a challenge tell real users from unknown names. The only gap left is after a deliberate change, and `mapsqld` says how many users it affects |
| Users without a password can't log in to a server | Let them in with an empty password | `CREATE USER x` without a password is for Part 10's privileges, not a way in |
| One thread answers every connection, one request at a time | A thread per connection | Without Part 9's locking, statements must not run at the same time anyway |
| Non-blocking sockets and a buffer per connection | A thread per connection | Without Part 9's locking, statements must not run at the same time anyway; a stalled client costs only its buffer |
| The limits in the table above, fixed in `mapsqld` | Command-line options for each | Sensible defaults first; options when someone needs other values |
| Failed logins slow down per address (3 free, then 1 s doubling to 30 s, forgotten after 15 minutes); there is no lockout | Lock the account after N failures; per-user delays | A lockout lets anyone lock a user out; per-address delays plus the per-address connection limit hold a guesser to a few tries a minute |
| A refused connection gets an Error in the clear, once it has sent its first message | Close at once | The client learns why, and the error arrives before the close, not lost to a reset |
| A dropped user's connections close at their next statement | Keep them until they close | Dropping a user should end their access |
| `--listen` takes IPv4 addresses only; clients connect over IPv4 or IPv6 | IPv6 listening too | Keeps the first server simple; `0.0.0.0` covers the usual case |
| New database files are `0600`, and `mapsqld` only warns about a file others can reach | Refuse to serve such a file; change its permissions | A warning can't break a setup that shares the file on purpose (a group of admins, say), and changing permissions behind someone's back would surprise them |
| A whole result travels in one message, up to 1 GiB | Results in batches | Matches the C API's whole-result step; batching comes with a cursor |
| A connection keeps one session, so its top-level variables last between calls | A new session per request | It's what the embedded connection does, so both modes behave the same |
| `--add-user` changes the password of a user that exists | Refuse, and need a separate `--set-password` | One command for the usual job; it says which it did |
