# Statements

> **Status: v0, accepted on 2026-12-24**, with later decisions (accepted on 2026-12-26) at the end. The
> parser accepts exactly this grammar (`tests/parser/` pins it down). Since Part 4, queries,
> INSERT/UPDATE/DELETE/TRUNCATE, CREATE/DROP/ALTER TABLE with constraints, views and EXPLAIN run
> (`tests/sql/` specifies what they do); scripting arrived in Part 5, indexes in Part 8,
> transactions in Part 9, and roles and privileges in Part 10.

A MapSQL script is a sequence of statements separated by `;`. At the top level the final `;` may
be left out; inside a block (the body of `IF`, `WHILE`, `FOR`, `TRY` or a function) every statement
ends with `;`.

```sql
CREATE TABLE orders (id BIGINT PRIMARY KEY, amount DECIMAL(10, 2), note TEXT)
  USING COLUMN;
INSERT INTO orders VALUES (1, 9.99, 'first'), (2, 120.00, NULL);
SELECT note, amount FROM orders WHERE amount > 10 ORDER BY amount DESC;
```

Grammar notation: `{ … }` repeats zero or more times, `[ … ]` is optional and `|` separates
alternatives. Words in capitals are keywords. Words that aren't
[reserved](lexical-structure.md#keywords), such as `LAYOUT`, `KEY` or `IF`, are keywords only in the
positions shown here and ordinary names everywhere else. `expression`, `name_chain` and `type_name`
come from [Expressions](expressions.md#grammar).

```ebnf
script        = [ statement { ";" statement } [ ";" ] ] ;
block         = { statement ";" } ;
name          = unquoted_name | quoted_name ;
column_list   = "(" name { "," name } ")" ;
```

## Queries

```ebnf
query         = [ with_clause ] compound [ order_by ] [ limit ] [ offset ] ;
with_clause   = "WITH" [ "RECURSIVE" ] cte { "," cte } ;
cte           = name [ column_list ] "AS" "(" query ")" ;
compound      = intersection { ( "UNION" | "EXCEPT" ) [ "ALL" ] intersection } ;
intersection  = select_core { "INTERSECT" [ "ALL" ] select_core } ;
select_core   = "SELECT" [ "DISTINCT" | "ALL" ] select_item { "," select_item }
                [ "FROM" table_ref { "," table_ref } ]
                [ "WHERE" expression ]
                [ "GROUP" "BY" expression { "," expression } ]
                [ "HAVING" expression ]
              | "VALUES" row { "," row }
              | "(" query ")" ;
row           = "(" expression { "," expression } ")" ;
select_item   = "*" | name "." "*" | expression [ [ "AS" ] name ] ;
table_ref     = table_primary { join } ;
table_primary = name_chain [ [ "AS" ] name ]
              | "(" query ")" [ "AS" ] name
              | "(" table_ref ")" ;
join          = [ "INNER" | "LEFT" [ "OUTER" ] | "RIGHT" [ "OUTER" ] | "FULL" [ "OUTER" ] ] "JOIN"
                table_primary ( "ON" expression | "USING" column_list )
              | "CROSS" "JOIN" table_primary ;
order_by      = "ORDER" "BY" order_item { "," order_item } ;
order_item    = expression [ "ASC" | "DESC" ] [ "NULLS" ( "FIRST" | "LAST" ) ] ;
limit         = "LIMIT" expression ;
offset        = "OFFSET" expression ;
```

- `INTERSECT` binds tighter than `UNION` and `EXCEPT`, which group left to right.
- Without `ALL`, a set operation removes duplicate rows (two `NULL`s count as equal). With `ALL`,
  `UNION ALL` keeps every row, `INTERSECT ALL` keeps a row as many times as it appears on both
  sides, and `EXCEPT ALL` removes one left row for each equal right row.
- `SELECT *` selects every column, and `o.*` every column of `o`.
- An alias may be written without `AS`: `SELECT count(*) total FROM orders o`.
- A query is a statement on its own, and also appears inside `INSERT`, `CREATE VIEW`, `FOR` loops,
  subqueries and `EXISTS`.

## Changing data

```ebnf
insert        = "INSERT" "INTO" name_chain [ column_list ] ( query | "DEFAULT" "VALUES" ) [ returning ] ;
update        = "UPDATE" name_chain [ [ "AS" ] name ] "SET" assignment { "," assignment }
                [ "WHERE" expression ] [ returning ] ;
assignment    = name "=" expression ;
delete        = "DELETE" "FROM" name_chain [ [ "AS" ] name ] [ "WHERE" expression ] [ returning ] ;
truncate      = "TRUNCATE" [ "TABLE" ] name_chain ;
returning     = "RETURNING" select_item { "," select_item } ;
```

```sql
INSERT INTO orders (id, amount) VALUES (3, 5.00) RETURNING id;
UPDATE orders SET amount = amount * 1.1 WHERE note IS NULL;
DELETE FROM orders WHERE amount < 1;
```

## Defining tables, indexes and views

```ebnf
create_table  = "CREATE" "TABLE" [ "IF" "NOT" "EXISTS" ] name_chain
                "(" table_element { "," table_element } ")" [ layout_clause ] ;
table_element = column_def | table_constraint ;
column_def    = name type_name { column_constraint } ;
column_constraint = [ "CONSTRAINT" name ]
                ( "NOT" "NULL" | "NULL" | "PRIMARY" "KEY" | "UNIQUE" | "DEFAULT" expression
                | "CHECK" "(" expression ")" | references ) ;
table_constraint = [ "CONSTRAINT" name ]
                ( "PRIMARY" "KEY" column_list | "UNIQUE" column_list | "CHECK" "(" expression ")"
                | "FOREIGN" "KEY" column_list references ) ;
references    = "REFERENCES" name_chain [ column_list ] { referential_action } ;
referential_action = "ON" ( "DELETE" | "UPDATE" )
                ( "CASCADE" | "RESTRICT" | "SET" "NULL" | "SET" "DEFAULT" | "NO" "ACTION" ) ;
layout_clause = "WITH" "LAYOUT" string | "USING" name ;

drop_table    = "DROP" "TABLE" [ "IF" "EXISTS" ] name_chain { "," name_chain } ;
alter_table   = "ALTER" "TABLE" name_chain alter_action ;
alter_action  = "ADD" [ "COLUMN" ] column_def
              | "ADD" table_constraint
              | "DROP" [ "COLUMN" ] name
              | "RENAME" [ "COLUMN" ] name "TO" name
              | "RENAME" "TO" name
              | "ALTER" [ "COLUMN" ] name ( "SET" "DEFAULT" expression | "DROP" "DEFAULT"
                | "SET" "NOT" "NULL" | "DROP" "NOT" "NULL" | "TYPE" type_name )
              | "SET" "LAYOUT" ( string | "USING" name ) ;

create_index  = "CREATE" [ "UNIQUE" ] "INDEX" [ "IF" "NOT" "EXISTS" ] name "ON" name_chain
                [ "USING" name ] "(" index_column { "," index_column } ")" ;  (* btree, hash, zonemap *)
index_column  = name [ "ASC" | "DESC" ] ;
drop_index    = "DROP" "INDEX" [ "IF" "EXISTS" ] name ;

create_view   = "CREATE" [ "OR" "REPLACE" ] "VIEW" [ "IF" "NOT" "EXISTS" ] name_chain [ column_list ]
                "AS" query ;
drop_view     = "DROP" "VIEW" [ "IF" "EXISTS" ] name_chain { "," name_chain } ;
```

**Indexes** make finding rows faster; they never change what a statement does, only how fast it
runs, and the optimizer picks them by itself (`EXPLAIN` shows when it does). There are three
kinds, picked with `USING`:

| Kind | Finds rows by | Notes |
|---|---|---|
| `btree` (the default) | equality, ranges (`<`, `<=`, `>`, `>=`, `BETWEEN`), `IN`, and a leading part of a key of several columns | Keys sort as `ORDER BY` sorts: NULL first. `ASC`/`DESC` set each column's order |
| `hash` | equality and `IN` on all of its columns | No `ASC`/`DESC` |
| `zonemap` | letting a scan skip whole row groups: it keeps each group's smallest and largest value of each column | Never `UNIQUE`; no `ASC`/`DESC`. Deleting rows doesn't narrow a group's range, so a zone map stays correct but may skip less |

```sql
CREATE INDEX orders_by_customer ON orders (customer_id);
CREATE UNIQUE INDEX users_email ON users USING hash (email);
CREATE INDEX events_by_day ON events USING zonemap (day);
DROP INDEX orders_by_customer;
```

- A `UNIQUE` index refuses two rows with the same key, as a `UNIQUE` constraint does: NULLs never
  collide, and the rows already there must be unique for it to be created. It is checked on the
  state a whole statement leaves, as constraints are.
- Every `PRIMARY KEY` and `UNIQUE` constraint has a unique B+tree index of the same name, made and
  dropped with it (`orders_pkey`); `DROP INDEX` refuses it. Foreign keys look up the key they
  reference through it.
- Index names are unique among the database's indexes (tables and views have names of their own).
  `DROP TABLE` drops the table's indexes.
- A key is the index's columns, encoded so that bytes sort as values do. An encoded key can be at
  most an eighth of a page (511 bytes with the default 4 KiB pages): a row whose key is longer
  can't be stored, and the statement fails with a `DataError` that names the index.
- `ALTER TABLE` keeps indexes up to date: a renamed column stays indexed, a changed type rebuilds
  the index, and a column an index uses can't be dropped until the index is.
- `SHOW INDEXES` (below) lists them; [layout maps](layouts.md) can declare them too.

**Layouts.** `USING ROW`, `USING COLUMN` and `USING PAX` pick a built-in layout. `WITH LAYOUT`
takes a string: if it starts with `{` it is the layout JSON itself, otherwise it is the path of a
JSON file. The JSON format is described in [Layout maps](layouts.md).

```sql
CREATE TABLE events (id BIGINT PRIMARY KEY, kind TEXT, payload TEXT)
  WITH LAYOUT '{"layout": "hybrid", "groups": [{"columns": ["id", "kind"]}, {"columns": ["payload"]}]}';
ALTER TABLE events SET LAYOUT USING COLUMN;
```

## Transactions

```ebnf
begin         = "BEGIN" [ "TRANSACTION" ] ;
commit        = "COMMIT" [ "TRANSACTION" ] ;
rollback      = "ROLLBACK" [ "TRANSACTION" ] [ "TO" [ "SAVEPOINT" ] name ] ;
savepoint     = "SAVEPOINT" name ;
release       = "RELEASE" [ "SAVEPOINT" ] name ;
```

Every statement runs in a transaction, which either happens completely or not at all, even if
the machine loses power halfway (`docs/internals/storage.md` describes the write-ahead log that
makes it so). Everything in the database is transactional: rows, tables, indexes, views,
functions, procedures and users.

**Autocommit.** Outside `BEGIN … COMMIT`, each top-level statement of a script is a transaction
of its own: it commits when it succeeds, and changes nothing when it fails. A block (`IF`,
`WHILE`, `FOR`, `TRY`) or a `CALL` at the top level is one statement, so a loop that inserts a
thousand rows commits once, at its end, or not at all.

**Explicit transactions.** `BEGIN` starts a transaction that lasts until `COMMIT` makes its
changes permanent or `ROLLBACK` undoes them. When `COMMIT` returns, the changes are on stable
storage. A statement that fails inside a transaction changes nothing, and the transaction goes on
with its earlier changes intact.

**Savepoints.** Inside a transaction, `SAVEPOINT name` marks a point to return to. `ROLLBACK TO
name` undoes everything since that point (the savepoint stays, so it can be rolled back to
again); `RELEASE name` forgets the savepoint, and those made after it, keeping their changes. Two
savepoints may share a name: the most recent one counts.

**`TRY`** runs its block as if inside a savepoint: when a statement in it fails, everything the
block changed is undone before `CATCH` runs.

**Where they work.** Transaction statements belong at the top level of a script, not inside a
block, a function or a procedure.

| Statement | When | Error |
|---|---|---|
| `BEGIN` | inside a transaction | a transaction is already in progress |
| `COMMIT`, `ROLLBACK` | outside one | there is no transaction in progress |
| `SAVEPOINT` | outside one | SAVEPOINT works only inside a transaction (start one with BEGIN) |
| `ROLLBACK TO s`, `RELEASE s` | no savepoint `s` | there is no savepoint s |
| any of them | in a block or routine | transaction statements can't be used inside a block, a function or a procedure |

### Connections and isolation

Several connections can use one database at the same time: the sessions of a server, or a
program that opens the same file twice. Each transaction reads a **snapshot**: the database as the
last commit before its `BEGIN` (or, in autocommit, before its statement) left it. It sees its own
changes, but not other connections' changes until it ends, so readers never wait for a writer
and never see half a transaction.

One transaction at a time may write. A transaction becomes the writer when it first changes
something; if another connection is writing then, that change fails with `Busy` ("the database
is locked: another connection is writing to it"), and the transaction can go on or roll back and
try again later. A transaction that has read its snapshot and then wants to write after another
connection has committed fails the same way ("the database changed since this transaction began;
roll back and try again"), because its snapshot is out of date. Together these make every
schedule of transactions serializable: the result is always the same as running them one after
another, in the order they committed.

A database file is used by one process at a time. While a program or a server has it open,
another process that opens it gets `Busy` ("the database file shop.db is in use by another
process").

## Users, roles and privileges

```ebnf
create_user   = "CREATE" "USER" [ "IF" "NOT" "EXISTS" ] name [ "WITH" user_option { user_option } ] ;
alter_user    = "ALTER" "USER" name "WITH" user_option { user_option } ;
user_option   = "PASSWORD" string | "SUPERUSER" | "NOSUPERUSER" ;
drop_user     = "DROP" "USER" [ "IF" "EXISTS" ] name ;
create_role   = "CREATE" "ROLE" [ "IF" "NOT" "EXISTS" ] name ;
drop_role     = "DROP" "ROLE" [ "IF" "EXISTS" ] name ;
grant         = "GRANT" privileges "ON" object "TO" name { "," name } [ "WITH" "GRANT" "OPTION" ]
              | "GRANT" name { "," name } "TO" name { "," name } ;
revoke        = "REVOKE" privileges "ON" object "FROM" name { "," name }
              | "REVOKE" name { "," name } "FROM" name { "," name } ;
object        = [ "TABLE" ] name_chain { "," name_chain } | "DATABASE" ;
privileges    = "ALL" [ "PRIVILEGES" ] | privilege { "," privilege } ;
privilege     = ( "SELECT" | "INSERT" | "UPDATE" | "REFERENCES" ) [ "(" name { "," name } ")" ]
              | "DELETE" | "CREATE" | "ALTER" | "DROP" | "TRUNCATE" ;
```

The second forms of `GRANT` and `REVOKE` give or take away membership of roles: `GRANT analyst TO
ada`. Part 10 added `ON DATABASE` and the column lists.

A user is a **superuser** or not (`NOSUPERUSER`, the default for a new user). Each option can be
given once; `ALTER USER` changes only the options it names, so `ALTER USER ada WITH SUPERUSER`
keeps the password. Only a superuser may create or drop users, change another user, or make or
unmake a superuser; anyone may change their own password.

**Who may do what.** A session in this process (embedded) has no user and may do anything, since
whoever opens the file has all of it anyway: privileges are real security on a
[server](server.md), where each session is its user's. A superuser may do anything. Everyone else
needs privileges, which come from three places:

- **Ownership.** Whoever creates a table, a view, a function or a procedure owns it, has every
  privilege on it, and may grant them. Objects made by a session without a user (or before Part
  10) have no owner, and only superusers have rights to them until they grant some.
- **Grants.** `GRANT SELECT, INSERT ON orders TO ada` gives the user or role `ada` those
  privileges on `orders`, adding to what it had. `WITH GRANT OPTION` lets the grantee grant them
  on. `REVOKE` takes them away (with columns, those columns of a grant limited to columns).
- **Roles.** A role is a name to hang privileges on: `CREATE ROLE analyst`, `GRANT SELECT ON
  orders TO analyst`, `GRANT analyst TO ada`. A user has the privileges of every role it belongs
  to, directly or through other roles (a cycle of roles is refused). Users and roles share one
  namespace, and a role can't log in. Only superusers create, drop, grant and revoke roles.

| Privilege | On | Lets its holder |
|---|---|---|
| `SELECT` | a table or view, or some of a table's columns | read it, anywhere in a statement |
| `INSERT` | a table, or some columns | insert rows (the columns left out take their defaults) |
| `UPDATE` | a table, or some columns | change those columns |
| `DELETE` | a table | delete rows |
| `TRUNCATE` | a table | truncate it |
| `REFERENCES` | a table, or some columns | make a foreign key that refers to them |
| `ALTER` | a table | `ALTER TABLE`, and make or drop its indexes |
| `DROP` | a table or view | drop it |
| `CREATE` | the database | make tables, views, functions and procedures |

**What a statement needs.** A query needs `SELECT` on every column it reads (in its select list,
`WHERE`, joins, subqueries, `RETURNING`, ...) and on at least one column of every table it reads,
so `count(*)` needs it too. A view is read with its owner's privileges: reading a view needs
`SELECT` on the view, and its own query is checked against the view's owner. `INSERT`, `UPDATE`
and `DELETE` need their privilege on the target table (for the columns given values, when it is
limited to columns), plus `SELECT` on what their expressions read. Functions and procedures run
with their caller's privileges; dropping one is for its owner or a superuser. `GRANT` and
`REVOKE` of privileges are for the object's owner, superusers, and holders of the privilege `WITH
GRANT OPTION`.

**Errors.** A statement that lacks a privilege fails with `PermissionDenied` before it changes
anything (or, for a foreign key, is undone): "ada may not SELECT the column salary of staff", "ada
may not DELETE from orders", "ada may not CREATE in this database", "only a superuser can create
roles". `tests/sql/privileges.test` specifies them, and `tests/unit/engine/privilege_matrix_test.cpp`
runs a matrix of users and statements both in this process and through a server.

**Dropping and renaming.** Dropping a table, view or routine drops its grants and its owner;
renaming one keeps them, and renaming or dropping a column carries its column grants along.
Dropping a user or role drops its grants and memberships; what it owned then has no owner.

## Scripting

```ebnf
let           = "LET" name [ type_name ] "=" expression ;
set_variable  = "SET" name "=" expression ;
if            = "IF" expression "THEN" block { "ELSEIF" expression "THEN" block } [ "ELSE" block ]
                "END" "IF" ;
while         = "WHILE" expression "DO" block "END" "WHILE" ;
for           = "FOR" name "IN" ( "(" query ")" | expression "TO" expression ) "DO" block "END" "FOR" ;
break         = "BREAK" ;
continue      = "CONTINUE" ;
return        = "RETURN" [ expression ] ;
raise         = "RAISE" expression ;
try           = "TRY" block "CATCH" block "END" "TRY" ;
call          = "CALL" name_chain "(" [ expression { "," expression } ] ")" ;
create_function = "CREATE" [ "OR" "REPLACE" ] "FUNCTION" name_chain "(" [ parameter { "," parameter } ] ")"
                "RETURNS" type_name "AS" "BEGIN" block "END" ;
create_procedure = "CREATE" [ "OR" "REPLACE" ] "PROCEDURE" name_chain "(" [ parameter { "," parameter } ] ")"
                "AS" "BEGIN" block "END" ;
parameter     = name type_name ;
drop_function = "DROP" ( "FUNCTION" | "PROCEDURE" ) [ "IF" "EXISTS" ] name_chain ;
```

```sql
LET total DECIMAL(12, 2) = 0;
FOR o IN (SELECT amount FROM orders) DO
  IF o.amount > 100 THEN
    SET total = total + o.amount;
  END IF;
END FOR;

CREATE FUNCTION tax(amount DECIMAL(10, 2)) RETURNS DECIMAL(10, 2) AS BEGIN
  RETURN amount * 0.2;
END;
```

`LET` declares a variable (its type comes from the value if none is written) and `SET` assigns to
one. `FOR` loops over the rows of a query, or over the integers from one bound to the other,
inclusive. Inside `CATCH`, the error that was raised can be inspected with `error_code()` and
`error_message()`.

**Variables.** A variable has a type for its whole life: `LET x DECIMAL(6, 2) = 3` or, without a
type, the type of its first value (`LET x = NULL` needs one written). `SET` converts the value to
that type as an `INSERT` converts values to a column's type. A variable lasts until the end of the
block it is declared in (the body of an `IF`, `WHILE`, `FOR` or `TRY`, or of a function); top-level
variables last for the whole session. A block sees the variables of the blocks around it, and may
declare its own of the same name.

**Names.** In a statement, a name may be a column or a variable. When it could be both, the
statement is an error that asks for the column to be qualified (`orders.amount`), so a variable
never silently stands in for a column or the other way round. `FOR o IN (query)` makes `o` a row,
whose fields are the query's columns: `o.amount`.

**Control flow.** `IF` and `WHILE` conditions, like `WHERE`, hold only when they are `TRUE`; `NULL`
counts as false. `FOR` over a query reads all of its rows before the first round, so the body may
change the tables it reads. `FOR` over a range evaluates both bounds once. `BREAK` leaves the
innermost loop and `CONTINUE` starts its next round.

**Output.** Every query a script runs, at any depth, produces its result: a loop that runs a
`SELECT` three times shows three results.

**Errors.** `RAISE` stops with its value, turned into text, as the error message (code `Raised`).
`TRY` runs its block; if a statement in it fails, the script goes on with the `CATCH` block, where
`error_code()` (`'DataError'`, `'Raised'`, …) and `error_message()` describe the error, and then
after `END TRY`. Errors that mean the database file or MapSQL itself is broken (`Corruption`,
`IoError`, `Internal`) aren't caught. Whatever the failed block changed before the error is undone
before `CATCH` runs (see Transactions).

**Functions and procedures.** A function computes a value and can be called wherever an expression
goes, once per row in a query; its arguments convert to its parameters' types and its `RETURN`
value to its result type, and it must end with `RETURN`. A function may read data, with
subqueries in its expressions and `FOR` loops, but not change it: `CREATE FUNCTION` refuses a body
with `INSERT`, `UPDATE`, `DELETE`, a definition, `CALL` or a query on its own. A procedure, run with
`CALL`, may do anything, and its queries show their results; its `RETURN` takes no value. Each call
runs in a frame of its own: it sees its parameters and its own variables, not the caller's.
Functions and procedures may call themselves and each other, up to 64 calls deep. They are stored
in the database and share one namespace; `DROP FUNCTION` and `DROP PROCEDURE` each drop only
their kind.

## Utility statements

```ebnf
show          = "SHOW" "TABLES" | "SHOW" "COLUMNS" "FROM" name_chain | "SHOW" "LAYOUT" name_chain
              | "SHOW" "INDEXES" [ "FROM" name_chain ] ;
explain       = "EXPLAIN" statement ;
vacuum        = "VACUUM" [ name_chain ] ;
```

`VACUUM` writes a table again (every table, without a name), with its rows, indexes and
constraints as they were, in the current [record format](../internals/storage.md#records): a file
from MapSQL 2.0 keeps its tables' wide records until then, and `VACUUM` gives them compact ones,
about a tenth smaller for rows of short text. The pages it frees go back to the file's free list.
Only superusers run it.

```sql
VACUUM;            -- every table
VACUUM orders;     -- one
```

## Statement keywords

A statement is recognized by its first word. These words start statements: `SELECT`, `WITH`,
`VALUES`, `(`, `INSERT`, `UPDATE`, `DELETE`, `TRUNCATE`, `CREATE`, `DROP`, `ALTER`, `BEGIN`,
`COMMIT`, `ROLLBACK`, `SAVEPOINT`, `RELEASE`, `GRANT`, `REVOKE`, `LET`, `SET`, `IF`, `WHILE`, `FOR`,
`BREAK`, `CONTINUE`, `RETURN`, `RAISE`, `TRY`, `CALL`, `SHOW`, `EXPLAIN` and `VACUUM`.

## Decisions

These choices, with the alternatives considered, were reviewed and accepted on 2026-12-24.

| Decision | Alternatives | Why |
|---|---|---|
| `BEGIN` always starts a transaction; function bodies are `AS BEGIN … END` | `BEGIN … END` blocks anywhere (SQL/PSM); `START TRANSACTION` | One meaning for a top-level `BEGIN`, as in PostgreSQL and SQLite |
| `LET` declares and `SET` assigns | `DECLARE` (SQL/PSM, BigQuery); assignment with `:=` | Short, and `SET` already means "assign" in `UPDATE` |
| Blocks end with `END IF`, `END WHILE`, `END FOR`, `END TRY` | A bare `END` | Mismatched blocks are easy to spot and give clear errors |
| `FOR i IN 1 TO 10` loops over integers | Only query loops | Counting loops are common in scripts |
| `TRY … CATCH … END TRY` for error handling | `EXCEPTION WHEN` handlers (PL/pgSQL) | Familiar from many languages, and simple to read |
| `WITH LAYOUT` takes inline JSON when the string starts with `{` | Always a file path | Lets tests, bindings and the shell define layouts without writing files |
| `INTERSECT` binds tighter than `UNION`/`EXCEPT` | All equal (SQLite) | Standard SQL and PostgreSQL |
| No `NATURAL JOIN` in v0 | Support it | It silently depends on column names matching; `USING` is explicit |
| The last top-level `;` is optional | Always required | Convenient for one-line queries in bindings |
| A name that is both a column and a variable is an error asking to qualify the column (chosen by the user on 2026-12-25) | Columns win; variables win | No silent surprises in either direction |
| Variables are block-scoped; top-level ones last for the session (chosen 2026-12-25) | Script-wide variables | Like most languages; the shell can keep values between statements |
| Functions may read but not change data; procedures may do anything (chosen 2026-12-25) | Functions may change data (PostgreSQL) | A function evaluated per row can't change the table being scanned |
| Every query a script runs shows its result, at any depth (chosen 2026-12-25) | Only top-level results | Easy to follow and to debug, as in T-SQL and psql |

## Later decisions

Reviewed and accepted on 2026-12-26.

Made while building Part 4.

| Decision | Alternatives | Why |
|---|---|---|
| `INTERSECT ALL` and `EXCEPT ALL` are allowed, as standard SQL defines them (the accepted grammar allowed `ALL` only after `UNION`) | `UNION ALL` only, as in SQLite | Standard SQL and PostgreSQL have them, and they cost nothing once set operations count rows |
| A select item without an alias is named after its column (`o.amount` → `amount`) or its text as written (`count(*)`, `a + 1`) | PostgreSQL's `?column?` and function names | The names SQLite gives, so results compare by name, and the shell's headings show what was computed |
| `GROUP BY` may name a select-list alias or position (`GROUP BY 1`); an input column of the same name wins over an alias. `ORDER BY` prefers the select list's names and positions, and otherwise sorts by any input expression | Only input columns | What PostgreSQL and SQLite accept, and what people write |
| `LIMIT NULL` means no limit; `LIMIT` and `OFFSET` must be constant integers of 0 or more | Expressions over the query's rows | PostgreSQL's rules; a limit that changes per row has no meaning |
| In `SELECT *`, a `JOIN … USING` column appears once, where the left side has it; for a `RIGHT JOIN` it is the right side's value, and for a `FULL JOIN` `coalesce(left, right)` | The SQL standard's order (USING columns first) | SQLite's order, which keeps `SELECT *` predictable for anyone reading the left table first |
| An INSERT or UPDATE value converts to its column's type as `CAST` converts numbers to numbers and text to `VARCHAR`/`TEXT` (rounding, and checking ranges and lengths); `DATE` and `TIMESTAMP` convert into each other; any other mismatch is a type error that suggests a `CAST` | Strict equality of types; SQLite's affinity | Numbers and text of the right kind are what people mean, while `'2026-12-24'` into a `DATE` column stays an explicit `CAST` as the types chapter promises |
| INSERT, UPDATE and DELETE read all their target rows first and check every new row before changing anything, so a bad row leaves the table untouched | Apply row by row | Without transactions (Part 9), this is what keeps a failed statement from half-applying |
| Constraints are checked on the state a whole statement leaves, after foreign key actions (so swapping two keys in one UPDATE works); a statement that breaks one changes nothing | Check row by row, as each row is written | Without transactions it is the only way to never leave a half-applied statement, and it is what the SQL standard means by checking at the end of the statement |
| `NO ACTION` and `RESTRICT` behave alike: both refuse to delete or re-key a referenced row | `NO ACTION` deferred to the end of a transaction | MapSQL has no deferrable constraints yet; until transactions (Part 9) there is nothing to defer to |
| Unnamed constraints get PostgreSQL's names: `orders_pkey`, `orders_email_key`, `orders_check`, `orders_customer_fkey` (with a number added if one is taken) | `SYS_C0012`-style generated names | Readable in error messages and familiar |
| `REFERENCES t` without columns means `t`'s primary key; the referenced columns must be a `PRIMARY KEY` or `UNIQUE` of `t`, and match in number and kind of type (integers with integers and `DECIMAL`s, text with text) | Allow any columns | The standard's rule: a reference must identify one row |
| `DROP TABLE` refuses a table another table's foreign key refers to | `CASCADE` that drops the constraint | No silent loss of a constraint; `DROP TABLE … CASCADE` can come later |
| A `CHECK` can't contain a subquery or an aggregate | Allow subqueries | The standard forbids them, and a CHECK should depend only on its own row |
| A view stores its query's text and is bound each time a query uses it, so it sees the tables as they are then; dropping something a view uses makes the view fail when used, with the reason | Bind once and store the plan; refuse to drop what views use | Simple and what SQLite does; dependency tracking can come later |
| Views can't be changed with INSERT, UPDATE or DELETE | Updatable views | Clear rules for which views are updatable are a feature of their own |
| `ALTER TABLE` rewrites the table's rows for any change to its columns (adding one fills it with its DEFAULT); a change the rows don't allow (NOT NULL on a NULL, a value CAST can't convert, a constraint the rows break) leaves the table as it was | Change only the catalog where possible | One code path that always checks the rows; tables are rewritten anyway when columns are added or dropped |
| A column a constraint uses can't be dropped, a column a CHECK uses can't be renamed (the CHECK's SQL names it), and a column in a key or a foreign key can't change its type | Drop or rewrite the constraints too | Nothing disappears silently; there is no `DROP CONSTRAINT` yet to do it explicitly |
| RAISE's error has a code of its own, `Raised`, and its message is the value as text | `DataError`, or SQLSTATE-style codes | A script's own errors are told apart from the engine's in `error_code()` and, from Part 6, in the C API |
| TRY catches every error except `Corruption`, `IoError` and `Internal` | Catch everything | Those mean the file or MapSQL is broken; carrying on would only make it worse |
| A statement in a script is bound each time it runs, with variables as constants of their current values | Bind once and read variables while running | Simple and always right (a variable's type and value are known when the statement starts); scripts are rarely hot enough for the cost to show |
| A function's body may not contain a query on its own (its queries are subqueries and FOR loops) | Run it and discard the rows | A query whose rows go nowhere is almost always a mistake in a function |
| A function sees NULL arguments (it isn't strict) | Make functions strict, as the built-ins are | A function can decide what NULL means for it (`coalesce`-like functions need that) |
| Functions and procedures can be nested 64 calls deep | Unlimited, or a setting | Recursion that runs away fails fast with a clear message instead of exhausting the stack |
| User functions can't be called in CHECK constraints or DEFAULTs | Allow them | Those are bound outside any script, and a constraint that depends on a function's body would change meaning when the function is replaced |

Made while building Part 8 (indexes).

| Decision | Alternatives | Why |
|---|---|---|
| Three kinds: `btree`, `hash`, `zonemap`, picked with `USING` | Only B+trees | The roadmap's three; a zone map is cheap where data arrives in order (dates, IDs) |
| `PRIMARY KEY` and `UNIQUE` always get a unique B+tree, named after the constraint | Make them only when asked | Checking a key then takes a lookup, not a read of the whole table |
| A key can be at most an eighth of a page; a longer one fails the statement | Keep a prefix in the tree and the rest in overflow pages (SQLite) | Every node then holds at least eight keys, so splits and merges stay simple; 511 bytes is plenty for the keys people index |
| Index names have a namespace of their own | One namespace with tables and views (PostgreSQL, SQLite) | A constraint's index is named after the constraint, and constraint names are already unique per table only |
| `SHOW INDEXES [FROM t]` lists name, table, kind, unique, columns and the constraint it belongs to | Only `.schema` in the shell | SQL can see what exists, as `SHOW COLUMNS` does |
| Constraints are checked through indexes; the rows that refer to a deleted or re-keyed row are found through an index on the foreign key's columns when there is one, and otherwise by reading the referencing table | Make an index for every foreign key, as MySQL does | PostgreSQL's choice: such an index costs on every insert, and many tables never delete or re-key the rows they refer to. Create one (`CREATE INDEX ... ON child (parent_id)`) where they do |
| A scan uses an index when a condition on its leading column is `=`, `IN`, a range or `BETWEEN` against something that doesn't depend on the scanned row (a constant, a parameter, a variable, an outer query's row); equality on more columns narrows further. The condition is still checked on each row found | Cost-based choice with statistics | Simple rules that always help on large tables and cost little on small ones; checking again keeps results exactly the same |

Made while fixing the security list (2026-12-25). The user chose a superuser flag now, with
table privileges left for Part 10.

| Decision | Alternatives | Why |
|---|---|---|
| `SUPERUSER` and `NOSUPERUSER` are options after `WITH`, next to `PASSWORD`, in any order | PostgreSQL's `CREATE ROLE … SUPERUSER` without `WITH` | One `WITH` list for every option, which Part 10 can extend (`LOGIN`, say) |
| A user's own `ALTER USER … WITH PASSWORD` needs no superuser, but changing their own `SUPERUSER` flag does | Only superusers change passwords | People can change their own password, but nobody can make themselves a superuser |
| A procedure runs with its caller's rights: a superuser calling a procedure another user wrote runs its user statements as a superuser | Run with the rights of the procedure's creator | Routines have no owner yet; owners and `SECURITY DEFINER` belong with Part 10's privileges |
| Users in a file from before this change open as non-superusers | Make them all superusers | The safe default: make one a superuser with `mapsqld FILE --add-user NAME --superuser`, or embedded with `ALTER USER name WITH SUPERUSER` |

Made while building Part 9 (transactions).

| Decision | Alternatives | Why |
|---|---|---|
| A statement that fails inside a transaction changes nothing, and the transaction goes on | PostgreSQL's aborted state, where every statement fails until ROLLBACK | What SQLite does, and friendlier in a shell; the statement is still all or nothing |
| A top-level block (`IF`, `WHILE`, `FOR`, `TRY`) or `CALL` is one autocommit transaction | Each statement inside commits by itself | A block reads as one unit, and a failure halfway leaves nothing behind |
| `TRY` undoes its block's changes before `CATCH` runs | Keep them, as before Part 9 | PL/pgSQL's rule: the handler starts from a known state |
| Transaction statements only at the top level of a script, not in blocks or routines | Allow `COMMIT` in procedures (PostgreSQL 11) | Keeps every block and routine inside one transaction; procedures that commit can come later |
| `SAVEPOINT` outside `BEGIN … COMMIT` is an error | Start a transaction, as SQLite does | PostgreSQL's rule: one way to start a transaction |
| `COMMIT` and `ROLLBACK` without a transaction are errors | A warning and nothing else (PostgreSQL) | A stray COMMIT usually means the script isn't doing what its author thinks |
| A transaction's snapshot is taken at `BEGIN` | At its first read (SQLite's deferred transactions) | Easy to reason about: what a transaction sees is fixed when it starts |
| A transaction becomes the writer at its first change, and a conflict fails at once with `Busy` | `BEGIN IMMEDIATE`; waiting with a timeout | No waiting means no deadlocks and no timeouts to tune; a client retries. A busy timeout can come with a threaded server |
| Writing on an out-of-date snapshot fails with `Busy` | Let it write (snapshot isolation, with write skew) | Together with one writer at a time this makes every schedule serializable, the isolation the roadmap promises |
| A database file is used by one process at a time; another gets `Busy` | Share the log between processes through shared memory (SQLite's `-shm` file) | Many connections in one process (a server, a program) cover the uses MapSQL has; sharing memory between processes is a big feature of its own |
| Closing a connection (or a session) rolls back its transaction | Commit it | What every database does: only COMMIT commits |

Made while building Part 10 (access control).

| Decision | Alternatives | Why |
|---|---|---|
| Whoever creates a table, view, function or procedure owns it and has every privilege on it | Only grants; a separate `ALTER … OWNER` | PostgreSQL's model: people can share what they make without asking a superuser |
| `CREATE` is a privilege on the database (`GRANT CREATE ON DATABASE TO ada`) | Anyone may create; a privilege per kind of object | One switch for "may make things", as PostgreSQL's schema `CREATE` is |
| Views run with their owner's privileges; reading one needs `SELECT` on it | The reader's privileges all the way down | Then a view can show some of a table to people who can't read the table, which is what views are for in access control |
| Functions and procedures run with their caller's privileges | Their owner's (`SECURITY DEFINER`) | The safe default, and what the procedure decision of the security fixes said; definer rights can come later |
| A query needs `SELECT` on at least one column of every table it reads | Only on the columns it names | Otherwise `SELECT count(*) FROM t` would count rows of a table its user can't read at all |
| UPDATE and DELETE need `SELECT` only on the columns their `WHERE` and expressions read | `SELECT` on the whole table | The SQL standard's rule, and PostgreSQL's |
| Users and roles share one namespace, and roles can't log in | Roles are users without passwords (PostgreSQL) | Keeps the users table as Part 6 made it; a name still means one thing |
| Only superusers manage roles and their members | Role admins (`WITH ADMIN OPTION`) | Simple, and roles are rare enough; admin options can come later |
| Objects without an owner (made embedded, or before Part 10) belong to superusers | Give them to the first user | Nobody gets rights nobody gave them |
| A foreign key needs `REFERENCES` on the columns it refers to, checked after CREATE or ALTER TABLE works them out | Check while parsing | The statement knows the referenced columns only once it has resolved them; a failure undoes the statement anyway |
| `OR REPLACE` (views, functions, procedures) needs the right to drop the old one (DROP on a view; owning a routine); the new one belongs to whoever made it, without the old grants | Keep the owner and grants | Replacing is dropping and making again; keeping grants on a different query could expose what the old one didn't |
| `SHOW` statements stay open to everyone | Hide objects the user can't read | Names aren't secret in MapSQL yet; hiding them is a feature of its own |

