# Storage format

> **Status: v0, accepted on 2026-12-24.** This chapter describes the file format as Parts 2 and 3
> build it. Until the write-ahead log arrives (Part 9) the format has no crash protection: a crash
> while changes are being written can leave the file inconsistent.

A MapSQL database is one file, divided into **pages** of equal size. The page size is chosen when
the database is created (a power of two from 512 to 65,536 bytes, 4,096 by default) and never
changes. Page *N* starts at byte *N* × page size. Every number in the file is little-endian, so a
database file is the same on every machine.

## Layers

| Layer | Source | Job |
|---|---|---|
| File | `src/storage/file.h` | Reads and writes bytes: a file on disk, or one in memory for tests |
| Page file | `src/storage/page_file.h` | Reads and writes whole pages, checking their checksums |
| Buffer pool | `src/storage/buffer_pool.h` | Keeps recently used pages in memory, with pin counts and page guards |
| Pager | `src/storage/pager.h` | Allocates and frees pages, and owns the file header |
| Page formats | `slotted_page.h`, `overflow.h` | What is inside a page |
| Records | `record.h`, `value_codec.h` | How a row's values become bytes |

## Every page's header

Each page starts with 16 bytes:

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | Checksum: CRC-32C of the page number (4 bytes) followed by bytes 4 to the end of the page |
| 4 | 8 | LSN of the page's last change: 0 until the write-ahead log arrives |
| 12 | 1 | Page type (below) |
| 13 | 3 | Reserved, 0 |

The checksum covers the page number too, so a page written in the wrong place is caught as well as
a damaged one. Reading a page whose checksum doesn't match fails with `Corruption`.

| Type | Value | Holds |
|---|---|---|
| File header | 1 | Page 0 |
| Free | 2 | Nothing: the page is on the free list |
| Overflow | 3 | Part of a value too big for the page that refers to it |
| Slotted | 4 | Cells of any length, addressed by slot number |
| Table root | 5 | A table's storage: the first page of its row group directory (Part 3) |
| Table directory | 6 | More of a row group directory (Part 3) |
| Row group | 7 | One row group's row count, deleted rows and blocks (Part 3) |
| Row block | 8 | Rows of a row-format column group (Part 3) |
| Column block | 9 | Rows of a column-format column group (Part 3) |
| B+tree leaf | 10 | A B+tree's entries, in key order (Part 8) |
| B+tree node | 11 | A B+tree's separators and children (Part 8) |
| Hash directory | 12 | A hash index's header and bucket list (Part 8) |
| Hash bucket | 13 | A hash index's entries for one bucket (Part 8) |

## The file header (page 0)

| Offset | Size | Field |
|---|---|---|
| 16 | 16 | Magic: `MapSQL format 2` and a 0 byte |
| 32 | 4 | Format version: 1 |
| 36 | 4 | Page size |
| 40 | 4 | Page count, page 0 included |
| 44 | 4 | First page of the free list (0xFFFFFFFF when it's empty) |
| 48 | 4 | Free page count |
| 52 | 4 | Reserved, 0 |
| 56 | 8 | Change counter: incremented each time the header is written |
| 64 | 64 | 16 root page numbers for the layers above (0xFFFFFFFF when unused) |

Opening a file checks the magic (so other files are rejected with a clear message), the version (a
newer one is `NotSupported`), the page size, the checksum, that the header's fields agree with each
other, and that the file is as long as the header says.

The page number 0xFFFFFFFF means "no page" everywhere, so a file has at most 2³² − 1 pages.

## Free pages

Freed pages form a linked list: each free page stores the number of the next one right after its
header (0xFFFFFFFF on the last), and the file header points at the first. `Allocate` takes the
first free page, or adds a page at the end of the file when the list is empty. A reused page comes
back zeroed. Freeing a page that is already free is reported as `Corruption`, because it would
otherwise make the list loop.

The file never shrinks yet; a later `VACUUM` can move pages and truncate it.

## Writing changes

Changed pages stay in the buffer pool until they are evicted or flushed. `Pager::Flush()` writes
every changed page, syncs the file, writes the header, and syncs again. The order means the header
never counts pages that aren't on disk. A crash between flushes loses the changes made since the
last one. With the write-ahead log (Part 9), commits will be atomic and durable.

## The buffer pool

The pool caches pages in a fixed number of frames (2,048 by default). Code reaches a page through
a **guard**: `ReadGuard` gives read-only access and `WriteGuard` read-write access, which also
marks the page changed. A guarded page is *pinned* and is never evicted. When a frame is needed
and none is empty, the **CLOCK** algorithm picks a victim: a hand sweeps the frames, skipping pinned
ones and giving recently used ones a second chance. A changed victim is written back first. If every
frame is pinned, the fetch fails with `ResourceExhausted`.

A page can have one `WriteGuard` or any number of `ReadGuard`s at a time, never both. MapSQL is
single-threaded until Part 9, so this is checked with assertions instead of waited for.

## Slotted pages

A slotted page holds cells (byte strings of 1 to page size − 36 bytes), each addressed by a slot
number that stays the same while the cell lives:

| Offset | Size | Field |
|---|---|---|
| 16 | 2 | Slot count |
| 18 | 2 | Reserved, 0 |
| 20 | 4 | Next page, for chains of slotted pages (0xFFFFFFFF if none) |
| 24 | 4 | Start of the cell area |
| 28 | 4 | Bytes inside the cell area that belong to no cell |
| 32 | 4 per slot | Slot entries: u16 offset of the cell (0 when the slot is empty), u16 length |

Cells are packed from the end of the page toward the slot entries. Deleting a cell leaves a hole
and empties its slot, which a later insert may reuse; empty slots at the end of the array are
dropped. When a cell fits only by using the holes, the page is compacted first: every cell moves
to the end of the page, and all the free space ends up in one piece.

## Overflow chains

A value too big for the page that refers to it moves to a chain of overflow pages:

| Offset | Size | Field |
|---|---|---|
| 16 | 4 | Next page of the chain (0xFFFFFFFF on the last one) |
| 20 | 4 | Bytes of the value in this page |
| 24 | | Those bytes |

The page that refers to the value keeps a 12-byte reference: the chain's first page (u32) and the
value's length (u64). Values are at most 1 GiB.

## Values

Fixed-size types take the size the [types chapter](../reference/types.md) gives them:

| Type | Bytes |
|---|---|
| `BOOLEAN` | 1: 0 or 1 (anything else is `Corruption`) |
| `SMALLINT`, `INTEGER`, `BIGINT` | 2, 4, 8: two's complement |
| `REAL`, `DOUBLE` | 4, 8: IEEE 754 |
| `DECIMAL(p, s)` | 8: the number × 10^s, as a two's complement integer |
| `DATE` | 4: days since 1970-01-01 |
| `TIME` | 8: microseconds since midnight |
| `TIMESTAMP` | 8: microseconds since 1970-01-01 00:00:00 |

`TEXT`, `VARCHAR` and `BLOB` store their bytes as they are (text is UTF-8).

## Records

A record holds one row's values for a fixed list of column types:

1. **Null bitmap**: (*n* + 7) / 8 bytes. Bit *i* (in byte *i* / 8, counting from the low bit) is set
   when column *i* is `NULL`.
2. **Fixed area**: each column in order. A fixed-size type takes its size; a variable-size type
   takes 8 bytes, a u32 offset of its bytes within the record and a u32 length. When the length's
   top bit is set, the bytes are an overflow reference. A `NULL` keeps its space, filled with
   zeros.
3. **Variable area**: the bytes of the variable-size values.

Every column starts at a known offset, so one column can be read without decoding the others. When
a record would be bigger than its page allows, its largest variable-size values move to overflow
chains, one at a time, until it fits.

For example, `(INTEGER 5, TEXT 'ab', BIGINT NULL)` is 23 bytes:

```text
04                          null bitmap: column 2 is NULL
05 00 00 00                 INTEGER 5
15 00 00 00  02 00 00 00    TEXT: offset 21, length 2
00 00 00 00 00 00 00 00     the NULL BIGINT's space
61 62                       'ab'
```

## Tables

A table's rows are stored as its [layout map](../reference/layouts.md) says (`src/table/`). The
rows are cut into row groups; each row group has a page recording its counts and, for each column
group, the first and last page of that group's **block**: the chain of pages holding the group's
part of the row group.

**Table root page** (type 5), the first page of the row group directory:

| Offset | Size | Field |
|---|---|---|
| 16 | 4 | Next directory page (0xFFFFFFFF if none) |
| 20 | 4 | Entries in this page |
| 24 | 4 | Row groups in the table |
| 28 | 4 | Last directory page (the root itself until it fills up) |
| 32 | 8 | Live rows in the table |
| 40 | 4 each | Entries: row group page numbers, in order |

**Table directory pages** (type 6) continue the list: the next page (u32) and the entry count
(u32) at 16 and 20, then the entries from 24.

**Row group page** (type 7):

| Offset | Size | Field |
|---|---|---|
| 16 | 4 | Rows in the row group |
| 20 | 4 | Deleted rows |
| 24 | 4 | First page of the delete bitmap's overflow chain (0xFFFFFFFF while nothing is deleted) |
| 28 | 4 | Column groups (must match the layout) |
| 32 | 8 per group | First and last page of each group's block |

The delete bitmap has a bit per row of the row group (*row_group_size* bits, rounded up to bytes),
set for deleted rows. Rows are only ever appended; an update deletes the old row and appends the
new one. A row's ID is its row group's number × *row_group_size* + its position in the row group.
Row IDs are internal: SQL never shows them, and a row gets a new ID when it is updated or when its
table's layout changes.

**Row block pages** (type 8) are slotted pages chained through their next-page field. Each cell is
the record of one row's values for the group's columns, in row order.

**Column block pages** (type 9) each hold a run of rows of the row group:

| Offset | Size | Field |
|---|---|---|
| 16 | 4 | Next page of the block (0xFFFFFFFF on the last) |
| 20 | 4 | Rows in this page |
| 24 | 8 per column | Offset and size (u32 each) of the column's mini-page |
| | | The mini-pages |

A mini-page starts with its encoding (one byte: 0 plain, 1 dict) and a null bitmap (one bit per
row). For `plain`, a fixed-size type follows with its rows' values (zeros for NULLs), and a
variable-size type with an 8-byte entry per row (u32 offset from the mini-page's start; u32 length,
the top bit marking an overflow reference) and then the bytes. For `dict` follow the dictionary
size *D* (u32), the *D* distinct values stored as plain values are, and a code per row: one byte
wide when *D* ≤ 256, two when *D* ≤ 65,536, otherwise four (0 for NULLs).

## The catalog

The catalog is a set of system tables, stored with the row layout like any other table and found
through the file header's root slots (`src/catalog/database.h`):

| Slot | Table | Columns |
|---|---|---|
| 0 | `mapsql_tables` | `id BIGINT, name TEXT, root BIGINT, layout TEXT` |
| 1 | `mapsql_columns` | `table_id BIGINT, position INTEGER, name TEXT, type TEXT, not_null BOOLEAN, default_sql TEXT` |
| 2 | `mapsql_constraints` | `table_id BIGINT, kind TEXT, name TEXT, columns TEXT, check_sql TEXT, references TEXT, referenced_columns TEXT, on_delete TEXT, on_update TEXT` |
| 3 | `mapsql_views` | `name TEXT, columns TEXT, sql TEXT` |
| 4 | `mapsql_routines` | `name TEXT, kind TEXT, parameters TEXT, returns TEXT, body TEXT` |
| 5 | `mapsql_users` | `name TEXT, salt BLOB, iterations BIGINT, stored_key BLOB, server_key BLOB, superuser BOOLEAN` |
| 6 | `mapsql_settings` | `name TEXT, value TEXT`; holds `password_iterations`, `catalog_version` (2), and the server's `server_key` and `login_secret` in hexadecimal |
| 7 | `mapsql_indexes` | `name TEXT, table_id BIGINT, kind TEXT, unique BOOLEAN, columns TEXT, descending TEXT, constraint TEXT, root BIGINT` |

Slots 2 to 7 came after the first file format; opening an older file adds the tables it lacks (and
indexes for its keys). `catalog_version` counts changes to a system table's columns: a file without
it has `mapsql_users` without `superuser`, and its users move to the new table when it opens.
`layout` holds the normalized layout JSON, so a database file describes itself completely. Names
starting with `mapsql_` are reserved.

## Indexes

An index (Part 8, `src/index/`) is kept in pages of its own, found through its `root` in
`mapsql_indexes`.

**Keys** are the indexed columns' values encoded so that comparing the bytes orders them as
`ORDER BY` does (`src/index/key.h`): each column is a tag (`00` for NULL, `01` for a value) and
then the value: integers, DECIMALs (unscaled), dates and times as 8 bytes big-endian with the sign
bit flipped; doubles as their bits, all flipped for a negative number and only the sign bit
otherwise; text and blobs as their bytes with each `00` written `00 FF`, then `00 00`. A descending
column has every byte flipped. A B+tree's entry is the key followed by the row ID (8 bytes,
big-endian), so entries are distinct and a key's rows are in ID order.

**A B+tree** (`src/index/btree.h`) has leaves and inner nodes in pages of their own type:

| Offset | Size | Holds |
|---|---|---|
| 16 | 2 | Entry count |
| 18 | 4 | A leaf's right sibling (0xFFFFFFFF for the last), an inner node's leftmost child |
| 22 | 2 | Reserved, 0 |
| 24 | | Entries, one after another: key length (2 bytes), key, then the row ID (8, a leaf) or a child page (4, an inner node) |

The root page never moves. A key can be at most an eighth of the page, less what an entry needs
besides the key: 499 bytes in 4 KiB pages, of which an index's key columns may use 491 (the rest is
the row ID).

**A hash index** (`src/index/hash_index.h`) uses linear hashing: its root holds the level (16, 4
bytes), the split pointer (20, 4), the entry count (24, 8) and a random seed (32, 8); every
directory page then holds its next page (40, 4), a count (44, 4) and bucket page numbers (48 on).
A bucket page holds an entry count (16, 2), the bucket's next page (18, 4), and entries from 24:
hash (8), key length (2), key, row ID (8).

**A zone map** is a small table of its own, `(group BIGINT, bounds BLOB)`, one row per row group:
for each indexed column, a byte saying whether the group has a non-NULL value, then the smallest
and largest value's keys, each with a 4-byte length.

## Decisions

These choices, with the alternatives considered, were reviewed and accepted on 2026-12-24.

| Decision | Alternatives | Why |
|---|---|---|
| One page size per database, 4 KiB by default | A page size per table | Pages of one size keep the buffer pool and the free list simple. Layouts tune storage within pages instead. |
| CRC-32C checksums on every page | No checksums; xxHash | Catches torn and misdirected writes and disk damage. CRC-32C is standard, and CPUs can compute it in hardware. |
| Little-endian everywhere | Native byte order | A database file can move between machines |
| CLOCK eviction | LRU; LRU-K; 2Q | Close to LRU's hit rate without a list to update on every access |
| Pin conflicts are assertions until Part 9 | Real latches now | MapSQL runs one statement at a time until then |
| A freed page's first bytes link the free list | Trunk pages listing many free pages (SQLite) | Simplest correct design; trunk pages can come with `VACUUM` |
| NULLs keep their space in a record | Leave them out | Any column can be found without decoding the ones before it |
| An updated row gets a new ID, and IDs never appear in SQL | Stable IDs, through in-place updates or a map from ID to location | Works the same in every layout, even when a value's size changes. Because IDs stay internal, stable IDs can be added later without changing any query. The cost: an update must change every index (Part 8), and an update must find all its rows before changing any (the Halloween problem) |
