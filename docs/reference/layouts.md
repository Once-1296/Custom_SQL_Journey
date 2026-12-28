# Layout maps

> **Status: v0, accepted on 2026-12-24.** Every JSON example on this page is checked by
> `tests/unit/layout/layout_docs_test.cpp`.

A **layout map** decides how a table's rows are physically stored: together by row, apart by
column, or anything in between. Queries never change: the same SQL gives the same answers in every
layout. Only speed and size differ.

The examples use this table:

```sql
CREATE TABLE orders (id BIGINT, customer_id BIGINT, status TEXT, amount DECIMAL(10, 2), note TEXT);
```

## Choosing a layout

A table gets its layout when it is created, and keeps it until `ALTER TABLE … SET LAYOUT` changes
it:

```sql
CREATE TABLE orders (...);                      -- the row layout
CREATE TABLE orders (...) USING COLUMN;         -- a built-in layout: ROW, COLUMN or PAX
CREATE TABLE orders (...) WITH LAYOUT '{"layout": "column"}';   -- a layout map
CREATE TABLE orders (...) WITH LAYOUT 'layouts/orders.json';    -- a layout map in a file
ALTER TABLE orders SET LAYOUT USING PAX;        -- rewrites the table's rows
SHOW LAYOUT orders;                             -- prints the layout map, defaults filled in
```

`WITH LAYOUT` takes inline JSON when the string starts with `{`, and otherwise the path of a JSON
file, relative to the current directory. The map is copied into the database, so the file isn't
needed afterwards: editing it later changes nothing until another `SET LAYOUT`.

## How storage is organized

Every layout splits the table's columns into **column groups**, and stores each group in one of two
formats:

- **row format**: each row's values for the group's columns are kept together, as a record. Reading
  or writing a whole row touches one place.
- **column format**: each column's values are kept together, many rows at a time. A query that reads
  a few columns of many rows reads only those columns, and similar values sit side by side.

Rows are also cut into **row groups** of `row_group_size` rows (2,048 unless you say otherwise).
Within a row group, each column group stores its part in its own chain of pages. In a
column-format group, each page holds a run of rows with one *mini-page* per column.

The four layouts are presets of these choices:

| Layout | Column groups | Good for |
|---|---|---|
| `row` | one row-format group with every column | reading and writing whole rows (transactional work) |
| `column` | one column-format group per column | scans and aggregates over a few columns (analytics) |
| `pax` | one column-format group with every column | both: each page holds whole rows, arranged by column inside |
| `hybrid` | the groups you choose | columns that are used together, stored together |

## The JSON format

A layout map is a JSON object. Only `layout` is required:

```json
{"layout": "column"}
```

| Key | Value | Default |
|---|---|---|
| `layout` | `"row"`, `"column"`, `"pax"` or `"hybrid"` | required |
| `row_group_size` | rows per row group: a whole number from 1 to 1,048,576 | `2048` |
| `groups` | the column groups, for `hybrid` only (below) | required for `hybrid`, not allowed otherwise |
| `encodings` | an object from column names to `"plain"` or `"dict"` | every column `"plain"` |

Each group in `groups` is an object:

| Key | Value | Default |
|---|---|---|
| `columns` | the group's columns, by name, in the order they are stored | required |
| `format` | `"row"` or `"column"` | `"row"` |

Every column must be in exactly one group:

```json
{
  "layout": "hybrid",
  "groups": [
    {"columns": ["id", "customer_id", "status"]},
    {"columns": ["amount"], "format": "column"},
    {"columns": ["note"], "format": "column"}
  ],
  "encodings": {"note": "dict"}
}
```

Column names are matched exactly, as they are stored: unquoted names in SQL are folded to lower
case, so a column created as `Amount` is `"amount"` here.

### Encodings

An encoding decides how a column-format group stores a column's values:

- `plain` stores each value as it is.
- `dict` gives each page a dictionary of the distinct values in it, and stores a small code for each
  row (one byte while a page has at most 256 distinct values). It suits columns with few distinct
  values, such as a status.

Encodings apply only to columns in column-format groups; asking for `dict` on a row-format column
is an error.

```json
{"layout": "pax", "row_group_size": 4096, "encodings": {"status": "dict", "customer_id": "dict"}}
```

### Big values

A `TEXT` or `BLOB` value too big to keep in its page moves to a chain of overflow pages, and the
page keeps a 12-byte reference. In row format this happens to any value over a quarter of a page,
and then, if a row would still not fit in a page, to its longest values; a row of many short
values stays whole in its page. In column format, it happens to any value over an eighth of a
page.

## What `SHOW LAYOUT` prints

`SHOW LAYOUT` prints the map with every default spelled out. Feeding its output back to
`ALTER TABLE … SET LAYOUT` gives the same layout.

```json
{
  "layout": "hybrid",
  "row_group_size": 2048,
  "groups": [
    {
      "columns": ["id", "customer_id", "status"],
      "format": "row"
    },
    {
      "columns": ["amount", "note"],
      "format": "column"
    }
  ],
  "encodings": {
    "note": "dict"
  }
}
```

## Errors

A layout map is checked when it is given, with the path of any problem:

```text
invalid layout: groups[1].columns[0]: there is no column "amont"
invalid layout: groups: the column "note" is in no group; every column needs one
invalid layout: encodings.status: "dict" needs a column-format group, but "status" is stored in row format
invalid layout: unknown key "page_size" (the keys are "layout", "row_group_size", "groups", "encodings", "indexes")
```

JSON that doesn't parse is a `SyntaxError`; a map that doesn't fit the table is `InvalidArgument`.
The page size is the database's, so a layout must also fit it: with 4 KiB pages a table can have
at most 508 column groups, and a row-format group's smallest record must fit in a page.

## Indexes

A layout map can declare the table's [indexes](statements.md#defining-tables-indexes-and-views),
which are part of how its rows are stored:

```json
{
  "layout": "column",
  "indexes": [
    {"columns": ["customer_id"]},
    {"name": "orders_by_status", "columns": ["status"], "using": "hash"},
    {"columns": ["id", "amount"], "using": "zonemap"},
    {"columns": ["customer_id", "id"], "unique": true, "descending": ["id"]}
  ]
}
```

| Key | Means | Default |
|---|---|---|
| `columns` | the indexed columns, in key order | (required) |
| `name` | the index's name | the table, the columns and `idx`: `orders_customer_id_idx` |
| `using` | `btree`, `hash` or `zonemap` | `btree` |
| `unique` | whether two rows may share a key | `false` |
| `descending` | columns (of `columns`) whose B+tree order is descending | none |

- `CREATE TABLE … WITH LAYOUT` makes the listed indexes with the table.
- `ALTER TABLE … SET LAYOUT` with an `"indexes"` key makes the table's indexes exactly those
  listed: an index whose definition is unchanged stays, a changed one is rebuilt, and one the
  map leaves out is dropped. Without the key, the indexes stay as they are. The indexes of
  `PRIMARY KEY` and `UNIQUE` constraints belong to the constraints, not the layout: a map never
  lists them.
- `SHOW LAYOUT` lists the table's other indexes, every default spelled out, when it has any; so its
  output fed to `SET LAYOUT` gives the same table.

## Editor support

[`docs/layout.schema.json`](../layout.schema.json) is a JSON Schema for layout maps. Editors that
understand JSON Schema can use it to check and complete layout files:

```text
{"$schema": "https://…/layout.schema.json", "layout": "column"}
```

(MapSQL itself rejects a `$schema` key in a layout map. Most editors can also map the schema to
files by name, such as `*.layout.json`, which keeps the files valid for MapSQL.)

## Decisions

These choices, with the alternatives considered, were reviewed and accepted on 2026-12-24.

| Decision | Alternatives | Why |
|---|---|---|
| Two group formats (row and column), with `pax` and `column` as presets | A distinct PAX format | One mini-page format serves both a single column (`column`) and all of them (`pax`) |
| Encodings set per column in a top-level `encodings` object | An `encoding` key per group | One place to look; a group's columns can differ |
| Dictionaries are per page | Per row group or per table | Pages can be appended to without rewriting earlier ones |
| Rows cut into row groups of 2,048 by default | No row groups; 122,880 as in DuckDB | A unit for deletes, appends and (in Part 8) zone maps, small enough for tests |
| Deletes are bits in a delete bitmap; an update deletes and appends, unless it can change the row in place (3.0) | Rewriting pages in place | Append-only blocks stay simple in every layout; an update that changes no indexed column and fits where the old values were needn't move the row |
| Unknown keys are errors | Ignore them | A typo such as `row_groupsize` is caught instead of silently ignored |
| The page size belongs to the database, not the layout | A page size per table | One buffer pool and one free list for the whole file |

## Later decisions

Reviewed and accepted on 2026-12-26.

Made while building Part 8.

| Decision | Alternatives | Why |
|---|---|---|
| Indexes are a layout map's `"indexes"` list, and `SET LAYOUT` with the key makes them exactly what it lists | Layout maps only add indexes; a separate index file | A map describes the table's whole physical side, so `SHOW LAYOUT` → `SET LAYOUT` round-trips; leaving the key out leaves indexes alone, so older maps keep working |
| Constraint indexes never appear in a map | List them too | They come and go with their constraints, which SQL defines; a map that dropped one would break the constraint |
| A default name of `table_column_..._idx` | Require a name | PostgreSQL's convention; most indexes don't need a chosen name |
| Zone maps are an index kind (`"using": "zonemap"`), not on by themselves | Keep them for every column of every column-format group | They cost a little on every insert; where data isn't in order they skip nothing |
