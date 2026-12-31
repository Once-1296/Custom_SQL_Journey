# Query planner

How a statement becomes the plan `EXPLAIN` shows. The binder makes a logical plan in the order the
SQL is written; the optimizer (`src/planner/optimizer.cpp`) rewrites it into one that gives the
same rows with less work; the executor runs it in batches of up to 2,048 rows, on several threads
where it can. The optimizer is rule-based: its choices come from the query's shape, the tables'
exact row counts and their unique keys, not from collected statistics.

## The rewrites, in order

1. **Constant folding.** A part of an expression that reads no column is evaluated once. A part
   whose evaluation fails stays as it is (`CASE WHEN FALSE THEN 1 / 0 END` is still valid), so
   the error happens only if a row reaches it.
2. **Decorrelation** (3.0). A correlated subquery would run again for every outer row, which
   makes a query quadratic. Two forms that real queries write run once instead:
    - `[NOT] EXISTS (SELECT ... FROM r WHERE r.k = o.k AND ...)`, a conjunct of a `WHERE`, becomes
      a **semi (anti) join** of the outer rows with `r` on the correlated conjuncts.
    - `o.x < (SELECT agg(...) FROM r WHERE r.k = o.k AND ...)`, correlated only through
      equalities, becomes a **left join** with `SELECT r.k, agg(...) ... GROUP BY r.k` on the
      keys. A key with no group gives NULL, as the subquery over no rows does. `count`, which gives
      0 there, keeps the subquery.

    Other correlated subqueries still run per outer row, using an index for the outer row's
    values where one fits.
3. **OR factoring** (3.0). `(a AND b) OR (a AND c)` becomes `a AND (b OR c)`, which is exact in
   SQL's three-valued logic too. A join key that every branch repeats then joins by hash instead
   of pairing every row with every other (TPC-H's Q19). An OR whose every branch has conditions
   on one table also gives that table a filter of its own, the OR of those conditions, so its scan
   drops rows before any join (Q7). The original OR stays, to decide the pairs.
4. **Predicate pushdown.** Conditions split at `AND` move as close to the scans as they can:
   through projections, sorts and `DISTINCT`, below an aggregate when they read only group
   columns, into the side of a join they read (as far as the join kind allows), and into scans. A
   condition on both sides of a cross join makes it an inner join.
5. **Join ordering** (3.0). The inner and cross joins of a query are ordered from estimated row
   counts instead of the order of its `FROM`. Starting from each input in turn, each step joins
   the connected input that gives the fewest rows, and the cheapest order wins. Estimates use
   each table's exact row count, a fixed share for each kind of filter, and for an equality
   between tables, the row count of the side whose unique key it covers (a foreign key's join
   finds one row per row). Below 1,000 rows in all, the written order is kept, so small queries'
   plans stay predictable.
6. **The hashed side** (3.0). A hash join reads one side into memory, so the smaller side is the
   one hashed. Inner joins swap sides, a `LEFT JOIN` with a small left side becomes a `RIGHT
   JOIN`, and a semi or anti join with a small left side hashes the left (`HASHING LEFT` in
   `EXPLAIN`).
7. **Index joins** (3.0). When a join's right side is a table scan whose index the join's
   equalities can look up, and the left side is small, each left row's key is looked up in the
   index instead of hashing the whole table (`USING INDEX` on the join). A user's home feed, the
   posts of the people they follow, reads only those posts. A lookup costs more than a scanned
   row (a descent, a page per row, a key conversion), so this happens only for a few thousand
   left rows at most.
8. **Projection pushdown.** Each scan reads only the columns something above it uses, which is
   where column layouts pay off.
9. **Index selection.** A scan whose filters compare a column with a constant, a parameter or an
   outer query's column reads through an index that finds those rows. A B+tree takes equalities
   on its first columns, then a range or `IN` on the next one. A hash index takes equalities on
   all its columns. A zone map takes ranges and equalities on any of its columns. The index that
   pins the most key columns wins, with a whole unique key first.
10. **Index order** (3.0). A top-N (`ORDER BY ... LIMIT n`) whose first sort keys are the order
    of a B+tree, after the columns its lookup pins, reads in that order and stops early. Once the
    top-N holds `n` rows, the first row past the last of them on those keys means every later
    one is too. The sort stays to break ties (`(1 IN ORDER)` in `EXPLAIN`). The same works
    through an index join whose right side's index orders by the sort's keys, taking only the
    first `n` matches of each left row: a feed's latest posts of each followee.

Subqueries' plans are optimized too. An internal option (`OptimizeOptions::use_indexes`)
keeps scans off indexes, so tests can compare results with and without them.

## Running in parallel

A connection uses one thread per core by default (`?threads=N`, `DatabaseOptions::threads`).
These run on worker threads, outside a transaction that has written:

- **Scans under an aggregate**: a full scan of at least 16 row groups of a column-format group
  splits into chunks of 8 row groups. Row and PAX groups stay on one thread, because they
  didn't gain.
- **The pipeline between the aggregate and its scan**: filters, projections and hash-join
  probes run on every worker (each with its own copy, all probing one hash table), and a join's
  build side is read the same way when it is such a pipeline (3.0).
- **Top-N** (3.0): `ORDER BY ... LIMIT` over a splittable scan keeps each chunk's first rows on
  a worker and merges them.

Chunks are merged in their order, so results are the same as a one-thread run's: the same group
order, and exact counts, integer and DECIMAL sums, min and max. REAL and DOUBLE sums can differ in
the last digits.

## Limits a statement runs within

Every scan's row group, every join's batch, each chunk a worker takes and each scripting loop's
iteration checks whether the statement should stop (3.0). That is a relaxed atomic load, and
the clock is read only when a limit is set. A statement stops with `MAPSQL_INTERRUPTED` when
`mapsql_interrupt` is called from another thread or its time limit passes
(`?statement_timeout=MS`, `mapsqld --statement-timeout`, 60 s by default for the server).

## Hashing keys

Hash joins and the one-column GROUP BY table hash their keys with a function seeded from the
operating system's random source when the process starts (3.0). Keys can't be chosen to share
buckets and make a join quadratic, and nothing's order depends on the seed: groups and join
matches come out in the order of their rows.

## Reading a plan

```sql
EXPLAIN SELECT t.post_id, p.author_id FROM post_tags t JOIN posts p ON p.id = t.post_id
WHERE t.tag = 'linux' ORDER BY t.created DESC, t.post_id DESC LIMIT 20;
```

```text
Limit 20
  Project post_id, author_id
    Sort t.created DESC, post_id DESC (1 IN ORDER)
      Project t.post_id, p.author_id, t.created
        InnerJoin ON (p.id = t.post_id) USING INDEX posts_pkey
          Scan post_tags AS t [post_id, created] USING INDEX post_tags_by_tag_created (tag = 'linux') IN REVERSE ORDER
          Scan posts AS p [id, author_id]
```

From the bottom: the tag's rows come from the `(tag, created)` index newest first (index
selection and index order), each looks up its post by primary key (an index join), and the sort
knows its first key is already in order, so it stops after the 20th row and its ties.
