# Transactions

Every statement runs in a transaction, which happens completely or not at all, even if the power
fails halfway.

## Autocommit and BEGIN

On its own, each statement commits by itself. Group statements with `BEGIN` and `COMMIT`:

```sql
CREATE TABLE accounts (id INTEGER PRIMARY KEY, balance INTEGER CHECK (balance >= 0));
INSERT INTO accounts VALUES (1, 100), (2, 50);

BEGIN;
UPDATE accounts SET balance = balance - 30 WHERE id = 1;
UPDATE accounts SET balance = balance + 30 WHERE id = 2;
COMMIT;
```

`ROLLBACK` undoes everything since `BEGIN`: rows, but also tables, indexes, views, functions and
users. A statement that fails inside a transaction changes nothing, and the transaction goes on.

## Savepoints

```sql
BEGIN;
INSERT INTO accounts VALUES (3, 10);
SAVEPOINT before_bonus;
UPDATE accounts SET balance = balance + 1000;
ROLLBACK TO before_bonus;        -- the bonus is gone; account 3 stays
RELEASE before_bonus;
COMMIT;
```

`TRY ... CATCH` in a script works the same way: if its block fails, what the block changed is
undone before `CATCH` runs.

## Several connections

Many connections can use one database at once: the clients of a server, or the connections of a
program that opens a file more than once (a connection pool, say). Each transaction reads a
**snapshot**: the database as the last commit before it began left it. So:

- readers never wait for a writer, and never see half of another transaction;
- one transaction writes at a time: another that tries to write gets `Busy` and can retry;
- a transaction whose snapshot is out of date (someone committed since it began) can't write
  either (`Busy`); roll it back and start again.

Together that is **serializable** isolation: transactions behave as if they ran one after
another. Another process can't open a file that one process has open (`Busy`).

## Durability

`COMMIT` returns once the transaction is on disk: its pages are written to a write-ahead log
(`shop.db-wal`) and synced. Checkpoints copy the log into the database file from time to time;
opening a database after a crash replays what the log committed. The
[storage chapter](../internals/storage.md) describes the log byte by byte; the test that crashes
at every one of 26,456 I/O points of a workload is in the [testing results](../results/testing.md).

Each commit waits for the disk, so commit in batches when you load data: the
[C++ bulk loader](../results/apps.md) shows how much that matters.

## In each language

| Language | Transactions |
|---|---|
| Python | PEP 249: autocommit off; `commit()`, `rollback()`; `with` commits or rolls back |
| JavaScript | `db.transaction(fn)` (nests with savepoints), `db.inTransaction` |
| Go | `db.Begin()` / `BeginTx` give a `*sql.Tx` |
| Rust | `db.transaction()?` gives a guard that rolls back unless committed |
| C++ | `mapsql::cpp::Transaction`, `db.Transaction(fn)` |
| C | `BEGIN`/`COMMIT` statements; `mapsql_in_transaction(db)` |
