# Choosing a layout

Every table in MapSQL is stored as **column groups** aligned by row: a group of columns is kept
together, and a table is split into **row groups** of a few thousand rows (2,048 by default). How
the columns are grouped is the table's **layout**, chosen per table:

| Layout | Groups | Good for |
|---|---|---|
| `row` | one group of every column, stored as records | reading and writing whole rows: OLTP, lookups by key |
| `column` | one group per column, stored as column pages | scans and aggregates over a few columns of wide tables: analytics |
| `pax` | one group per column, all of a row group's columns side by side in each page | a middle ground: column-wise reads without scattering a row over many pages |
| `hybrid` | any grouping you write | tables with a hot narrow part and a cold wide part |

Queries are the same SQL whatever the layout: the layout changes speed, never results (the test
suite runs every SQL test under every layout).

## Picking one

```sql
CREATE TABLE orders (id BIGINT PRIMARY KEY, customer BIGINT, amount DECIMAL(10, 2));   -- row
CREATE TABLE clicks (at TIMESTAMP, page TEXT, ms INTEGER) USING COLUMN;
CREATE TABLE readings (station BIGINT, at TIMESTAMP, value DOUBLE) USING PAX;
```

A **layout map** says more, as JSON, inline or in a file:

```sql
CREATE TABLE articles (id BIGINT PRIMARY KEY, title TEXT, author TEXT, body TEXT, tags TEXT)
  WITH LAYOUT '{
    "layout": "hybrid",
    "row_group_size": 4096,
    "groups": [
      {"columns": ["id", "title", "author"]},
      {"columns": ["body"], "format": "column"},
      {"columns": ["tags"], "format": "column"}
    ],
    "encodings": {"tags": "dict"}
  }';
```

Here the listing page's columns (`id`, `title`, `author`) stay together as records, the big
`body` is kept apart so listing articles never reads it, and `tags`, with few distinct values,
is dictionary-encoded. `SHOW LAYOUT articles` prints the layout with every default spelled out;
`ALTER TABLE articles SET LAYOUT USING COLUMN` rewrites the table into another layout. The
[layout maps reference](../reference/layouts.md) has the whole format, and
[`docs/layout.schema.json`](https://github.com/Once-1296/Custom_SQL_Journey/blob/v2/part_11/docs/layout.schema.json)
lets editors complete and check layout files.

## What it buys

On a table bigger than the cache, a scan of a row layout reads every byte of every row, while a
column layout reads only the columns the query names. The [benchmark](../results/benchmarks.md)
shows the column layout aggregating faster than the row layout, and both faster than SQLite on
group-by aggregates; the [JavaScript analytics app](../results/apps.md) shows the column layout
with a zone map pulling ahead as the table grows.

The price: a column layout spreads one row over several pages, so lookups and updates of whole
rows touch more pages. Keep OLTP tables in `row`, analytics tables in `column` or `pax`, and use
`hybrid` when one table is both.
