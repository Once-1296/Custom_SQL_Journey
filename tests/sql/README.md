# SQL tests

These files specify what statements do, in the sqllogictest format that SQLite, DuckDB and
CockroachDB use. Each file runs from top to bottom on a fresh in-memory database, once for every
built-in layout (`row`, `column` and `pax` as the default for `CREATE TABLE`), so the same
statements must give the same results however the tables are stored.

A file is a sequence of records separated by blank lines. Lines starting with `#` are comments.

```text
statement ok
CREATE TABLE t (a INTEGER, b TEXT)

statement error there is no table u
SELECT * FROM u

query IT rowsort
SELECT a, b FROM t
----
1	one
2	NULL
```

- `statement ok`: the SQL that follows must run without an error.
- `statement error <message>`: it must fail with exactly this message.
- `query <types> [rowsort]`: it must succeed with one column per letter of `<types>`, and the rows
  after `----`, one per line with the values separated by tabs. A script whose statements produce
  several results (a loop's queries) gives the rows of all of them, in order. Without `rowsort` the
  rows must come in exactly that order, so use it only when the query has an `ORDER BY` that
  settles the order; with `rowsort` the rows are compared sorted as text.
- Type letters: `I` for `SMALLINT`, `INTEGER` and `BIGINT`, `R` for `REAL` and `DOUBLE`, `D` for
  `DECIMAL`, `T` for `TEXT` and `VARCHAR`, `B` for `BOOLEAN`, and `?` for the others.
- Values are shown as the shell shows them; `NULL` is `NULL` and empty text is `(empty)`.
- `connection <name>` on a line of its own runs the records after it on another connection to
  the same database (made the first time the name is used); `connection default` goes back to
  the first one. `transactions.test` uses it to show what one connection sees of another's
  transactions.

The runner is `tests/unit/sql/sql_logic_test.cpp`; each file and layout is a test named
`<file>__<layout>`, so `ctest --preset dev -R SqlLogic` runs them all. After a deliberate change in
behavior, `MAPSQL_UPDATE_GOLDEN=1 build/dev/tests/mapsql_unit_tests --gtest_filter='*SqlLogic*'`
rewrites the expected results and error messages; review them with `git diff` before committing.
