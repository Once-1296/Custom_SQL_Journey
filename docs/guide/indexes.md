# Indexes

Three kinds, each for a different question:

| Kind | Finds | Use it for |
|---|---|---|
| `btree` (the default) | equal keys, ranges, `IN` lists, prefixes of multi-column keys | most indexes |
| `hash` | equal whole keys | lookups by an exact key, where ranges never come up |
| `zonemap` | which row groups may hold a value in a range | columns whose values arrive in order (times, sequence numbers), on big tables |

```sql
CREATE TABLE visits (id BIGINT PRIMARY KEY, at TIMESTAMP, page TEXT, user_id BIGINT);
CREATE INDEX visits_user ON visits (user_id);                 -- a B+tree
CREATE INDEX visits_page ON visits USING hash (page);
CREATE INDEX visits_at ON visits USING zonemap (at);
CREATE UNIQUE INDEX visits_unique ON visits (user_id, at);
SHOW INDEXES FROM visits;
DROP INDEX visits_page;
```

`PRIMARY KEY` and `UNIQUE` constraints get a unique B+tree of their own, named after the
constraint, which every insert and update checks through. Indexes can also be declared in a
layout map (`"indexes": [...]`, see [layout maps](../reference/layouts.md)).

## When they are used

The optimizer picks an index for a scan when a condition on the index's leading columns is `=`,
`IN`, a range or `BETWEEN` against something that doesn't depend on the scanned row: a constant,
a parameter, a variable. A zone map lets a scan skip whole row groups instead. Either way every
condition is still checked on each row found, so an index never changes a result: the test
suite runs every random query with and without indexes and compares. `EXPLAIN` shows the choice:

```sql
EXPLAIN SELECT page FROM visits WHERE user_id = 42;
```

## What they cost

Every index is kept up to date by every `INSERT`, `UPDATE` and `DELETE` (an update changes a
row's ID, so it changes every index of its table). An index for a foreign key isn't made for you:
create one (`CREATE INDEX ... ON child (parent_id)`) when parents are deleted or re-keyed often.
