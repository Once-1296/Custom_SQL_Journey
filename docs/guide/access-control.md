# Users and privileges

A program that opens a database file directly has all of it: whoever can read the file can read
everything in it. Users and privileges are real security on a [server](server.md), where every
connection logs in as a user.

## Users and roles

```sql
CREATE USER ada WITH PASSWORD 'correct horse battery staple';
CREATE USER root WITH PASSWORD 'another long secret' SUPERUSER;
CREATE ROLE analyst;
GRANT analyst TO ada;
```

Passwords are kept only as SCRAM-SHA-256 keys. A superuser may do anything; only superusers
manage users and roles. Users and roles share one namespace, and a role can't log in.

## Privileges

```sql
GRANT SELECT ON orders TO analyst;                    -- every column
GRANT SELECT (id, placed) ON customers TO analyst;     -- some columns
GRANT INSERT, UPDATE (status) ON orders TO ada;
GRANT CREATE ON DATABASE TO ada;                      -- may make tables (and owns them)
GRANT SELECT ON orders TO ada WITH GRANT OPTION;      -- may pass it on
REVOKE UPDATE (status) ON orders FROM ada;
```

| Privilege | Lets its holder |
|---|---|
| `SELECT` | read the table or view (or the columns listed) |
| `INSERT`, `UPDATE` | insert rows; change the columns listed, or all |
| `DELETE`, `TRUNCATE` | delete rows; truncate |
| `REFERENCES` | make a foreign key that refers to the table |
| `ALTER`, `DROP` | alter the table (and its indexes); drop it |
| `CREATE` (on the database) | make tables, views, functions and procedures |

Whoever creates something owns it and has every privilege on it. A view is read with its
owner's privileges, so `GRANT SELECT ON some_view` can show part of a table to people who can't
read the table. A missing privilege fails the statement before it changes anything: `ada may not
SELECT the column salary of staff`.

The [statements reference](../reference/statements.md#users-roles-and-privileges) has the
complete rules; the test that runs a matrix of users and statements in both modes is described in
the [testing results](../results/testing.md).
