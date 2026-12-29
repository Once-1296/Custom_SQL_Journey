# Storage format

> **Status: v0, accepted on 2026-12-24**, with later parts' decisions (accepted on 2026-12-26) at the end.
> This chapter describes the file format as Parts 2, 3 and 8 build it, and the write-ahead log
> that Part 9 adds, which makes every transaction atomic and durable.

A MapSQL database is one file, divided into **pages** of equal size. The page size is chosen when
the database is created (a power of two from 512 to 65,536 bytes, 4,096 by default) and never
changes. Page *N* starts at byte *N* × page size. Every number in the file is little-endian, so a
database file is the same on every machine.

## Layers

| Layer | Source | Job |
|---|---|---|
| File | `src/storage/file.h` | Reads and writes bytes: a file on disk, or one in memory for tests |
| Page file | `src/storage/page_file.h` | Reads and writes whole pages, checking their checksums |
| Write-ahead log | `src/storage/wal.h` | The log file's frames: appending, reading, recovery |
| Page store | `src/storage/page_store.h` | The committed pages, shared by every connection: snapshots, the one writer, checkpoints |
| Buffer pool | `src/storage/buffer_pool.h` | Keeps recently used pages in memory, with pin counts and page guards |
| Pager | `src/storage/pager.h` | One connection's view: transactions, savepoints, allocation, the file header |
| Page formats | `slotted_page.h`, `overflow.h` | What is inside a page |
| Records | `record.h`, `value_codec.h` | How a row's values become bytes |

## Every page's header

Each page starts with 16 bytes:

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | Checksum: CRC-32C of the page number (4 bytes) followed by bytes 4 to the end of the page |
| 4 | 8 | Reserved for an LSN, 0: the log holds whole pages, so pages need none |
| 12 | 1 | Page type (below) |
| 13 | 3 | Reserved, 0, except byte 13 of a table root page, the table's record version (below), and of a B+tree page, its flags (Indexes) |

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
| 52 | 4 | Database ID: random, made with the file, so a log is only ever applied to its own database (0 in files made before Part 9) |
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

`VACUUM` gives space back. While it runs the pager **compacts**: it keeps the free pages in
memory and hands out the lowest-numbered one, so each table written again fills the space at the
front of the file that the old rows left. Only the first copy has to go past the old end, so that
table is written once more, into the space freed since, and then the catalog's own tables, whose
rows changed as the tables moved. At the end the free pages at the end of the file are dropped
from it (the header's page count goes down) and the rest are linked again, lowest first. The
checkpoint that writes the new header then truncates the database file, after syncing it, so a
crash in between leaves a file longer than its header says, which opening accepts. Rolling back
ends compacting with everything else, and a commit while compacting is refused, since the free
list in the file isn't kept up to date until it ends.

## The write-ahead log

Changes never go into the database file directly. A transaction appends the pages it changed to
a second file, the **write-ahead log** (`shop.db-wal` next to `shop.db`), as **frames**, and marks
its last frame as the commit; COMMIT returns once the log is synced. To read a page, a connection
takes its newest committed version from the log, or from the database file if the log has none.
From time to time a **checkpoint** copies committed pages from the log into the database file,
and the log starts over. After a crash, the log's committed frames are copied in when the
database is opened again, and anything after the last commit is ignored. This is SQLite's WAL
design, with whole pages as the unit of change.

A log is either empty or starts with a 48-byte header:

| Offset | Size | Field |
|---|---|---|
| 0 | 16 | Magic: `MapSQL log` and six 0 bytes |
| 16 | 4 | Log format version: 1 |
| 20 | 4 | Page size: the database's |
| 24 | 4 | Database ID: the file header's (offset 52) |
| 28 | 4 | Reserved, 0 |
| 32 | 8 | Salt: random, new each time the log starts over |
| 40 | 4 | Checksum: CRC-32C of bytes 0 to 39 |
| 44 | 4 | Reserved, 0 |

Frame *i* (from 0) starts at byte 48 + *i* × (24 + page size): a 24-byte frame header, then the
page exactly as it will be in the database file, its own checksum included.

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | Page number |
| 4 | 4 | Commit: in a transaction's last frame, the database's page count after it; 0 in the others |
| 8 | 8 | Salt: the log header's |
| 16 | 4 | Checksum: CRC-32C of bytes 0 to 15 and the page, continuing from the previous frame's checksum (the header's, for frame 0) |
| 20 | 4 | Reserved, 0 |

**Validity.** A frame counts only if its salt is the header's and its checksum is right. Because
each checksum continues from the one before, a frame is valid only after every frame before it
in this generation of the log: a torn write ends the log, and so does a stale frame (from a
rolled-back transaction, or from before the log last started over, which had another salt).

**Committing.** The changed pages go to the log, page 0 among them when the file header changed;
the last of them carries the commit mark. The log is synced, and only then does COMMIT return and
the new versions become visible to transactions that start afterwards. A read-only transaction
writes nothing.

Frames wait in memory and go to the file several at a time, in one write: up to 64, or all of a
transaction's frames before its commit mark. The commit frame is written last, on its own. If a
write of the earlier frames fails, the commit mark is certainly not on disk, and COMMIT can be
tried again; a failed write of the commit frame may have reached the disk, so it stops the
database until it is opened again (and recovery decides).

**Recovery.** Opening a database reads its log from the start. Valid frames up to the last commit
mark are the committed ones; anything after them is a transaction that never committed. Those
frames are copied into the database file (the newest frame of each page wins), the file is synced,
and the log is emptied. A log whose header is damaged, or whose page size or database ID isn't the
database's, is ignored; so is any log beside an empty database file, which starts a new database.

**Checkpoints.** When a commit leaves 1,000 frames or more in the log, the committing connection
copies the newest committed version of each logged page into the database file (each run of
consecutive pages in one write) and syncs it. A
reader whose snapshot is older than the latest commit (an open transaction, say) needs the pages
as they were: the copy stops at the oldest snapshot in use, and the rest waits for the next
checkpoint. Once everything is copied and no reader needs the log, the log is emptied; its next
frame writes a new header with a new salt. When the last connection closes, a final checkpoint
copies everything and the log file is deleted.

**Why a crash can't break a transaction.** The database file only ever receives pages from
committed frames, and the log is only emptied after the database file has been synced, so at
every moment the database file plus the log's committed frames hold the latest committed state.
A crash before a commit's sync loses that transaction, whose frames are either missing or
invalid; a crash after it loses nothing.

**Snapshots.** In memory, an index lists each page's frames. A frame number never repeats, even
after the log starts over, and a snapshot is the number of the last commit frame it sees: reading
page *P* at snapshot *S* takes *P*'s newest frame numbered *S* or less, or the database file.

**A writer's own pages.** A transaction's changed pages stay in its connection's cache. When the
cache has to evict one, it goes to the log as a frame without the commit mark; readers never see
it, because their snapshots end before it. A rollback forgets such frames: the next transaction
writes over them.

**Savepoints** (and each statement inside a transaction, which must change all or nothing) use an
undo list in memory. When a page first changes after a savepoint, the connection notes how to get
it back: a copy of it if it was already changed in the cache, and otherwise which frame (or the
committed version) holds it. `ROLLBACK TO` restores those pages, newest note first. A page that
was evicted to the log after the savepoint leaves a frame behind that is no longer its newest
version; when the transaction commits, such a page is written to the log once more, so that
recovery, which keeps each page's last frame before the commit mark, gets the right version.

**Locks.** A process holds an exclusive lock on the database file (`flock`) while it has the
database open, so another process can't open it; on Windows the file's sharing mode does the
same. Only the lock's holder touches the log.

**I/O errors.** An error while reading, or while evicting a page to the log, fails the statement,
which rolls back. An error while committing leaves it unknown whether the commit reached the disk,
so the database then refuses every statement with `IoError` until it is closed; opening it again
runs recovery, which finds the transaction either committed or not. An error during a checkpoint
leaves the log as it was, to be copied again later.

## The buffer pool

Each connection has a pool of its own, which caches pages in up to a fixed number of frames
(2,048 by default; a frame's memory is taken when it is first used). Code reaches a page through
a **guard**: `ReadGuard` gives read-only access and `WriteGuard` read-write access, which also
marks the page changed. A guarded page is *pinned* and is never evicted. When a frame is needed
and none is empty, the **CLOCK** algorithm picks a victim: a hand sweeps the frames, skipping pinned
ones and giving recently used ones a second chance. A changed victim is written back first. If every
frame is pinned, the fetch fails with `ResourceExhausted`.

A page can have one `WriteGuard` or any number of `ReadGuard`s at a time, never both. A pool
belongs to one connection, which one thread uses at a time, so this is checked with assertions
instead of waited for. When another connection commits, the pages it changed are dropped from this
connection's pool when its next transaction begins.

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
   takes an **entry**, the offset of its bytes within the record and their length. When the
   length's top bit is set, the bytes are an overflow reference. A `NULL` keeps its space, filled
   with zeros.
3. **Variable area**: the bytes of the variable-size values.

Every column starts at a known offset, so one column can be read without decoding the others. When
a record would be bigger than its page allows, its largest variable-size values move to overflow
chains, one at a time, until it fits.

Records come in two versions, which differ only in their entries:

| Version | Entry | Used by |
|---|---|---|
| 1, compact | 4 bytes: a u16 offset and a u16 length | Tables made since MapSQL 2.1 in files whose pages are 32 KiB or smaller |
| 0, wide | 8 bytes: a u32 offset and a u32 length | Tables MapSQL 2.0 made, and tables in files of 64 KiB pages |

A u16's top bit is the overflow flag, so a compact entry reaches 32,767 bytes, which is enough for
any record in a page of up to 32 KiB. Each table keeps its version in byte 13 of its root page,
where MapSQL 2.0 wrote 0: a file from 2.0 opens, reads and changes as it is, its tables still
writing wide records. `VACUUM` (or `ALTER TABLE ... SET LAYOUT`) writes a table again, with
compact records. The four bytes saved for each variable-size value of each row are about a tenth of
a typical row of short text.

For example, `(INTEGER 5, TEXT 'ab', BIGINT NULL)` is 19 bytes as a compact record:

```text
04                          null bitmap: column 2 is NULL
05 00 00 00                 INTEGER 5
11 00  02 00                TEXT: offset 17, length 2
00 00 00 00 00 00 00 00     the NULL BIGINT's space
61 62                       'ab'
```

and 23 as a wide one, whose entry is `15 00 00 00  02 00 00 00` (offset 21, length 2).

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
set for deleted rows. Rows are appended at the end. An update changes a row where it is when no
column of a B+tree or hash index changes and the new values fit: a row-format group's new record
in its page (replacing the old cell), a column-format group's fixed-size, plain-encoded values in
their mini-page. Otherwise it deletes the old row and appends the new one. A row's ID is its row
group's number × *row_group_size* + its position in the row group. Row IDs are internal: SQL
never shows them, and a row gets a new ID when an update moves it or when its table's layout
changes.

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
| 6 | `mapsql_settings` | `name TEXT, value TEXT`; holds `password_iterations`, `catalog_version` (4), and the server's `server_key` and `login_secret` in hexadecimal |
| 7 | `mapsql_indexes` | `name TEXT, table_id BIGINT, kind TEXT, unique BOOLEAN, columns TEXT, descending TEXT, constraint TEXT, root BIGINT` |

Slots 2 to 7 came after the first file format; opening an older file adds the tables it lacks (and
indexes for its keys). `catalog_version` counts changes to a system table's columns and to the format: a file without
it has `mapsql_users` without `superuser`, and its users move to the new table when it opens;
version 3 allows compact records (2.1) and version 4 B+tree key-length hints (3.0). Opening a file
raises its version to the current one, so an older MapSQL refuses it from then on instead of
misreading it.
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
| 22 | 2 | Key-length hint: 1 + the length every key in the node has, or 0 (lengths differ, or MapSQL 2.x wrote the node) |
| 24 | | Entries, one after another: key length (2 bytes), key, then the row ID (8, a leaf, unless the key holds it) or a child page (4, an inner node) |

Byte 13 of every node holds the tree's flags. Bit 0 says the tree's leaf keys end with their
values, so a leaf stores none after them: an index's entry already ends with its row ID, which
2.x stored a second time as the value. Every index made by 3.0 sets it, which takes 8 of a
BIGINT index's 27 bytes per entry; trees from 2.x files keep their values and the bit clear. Every
node of a tree has the same bit, read from the root when the tree is opened; a node that differs
is damage.

With the key-length hint, entry *i* starts at a fixed stride (24 + *i* × (2 + length + 8, 0 or 4)),
so a lookup binary-searches the node; without it, the entries are walked one by one. Every
change keeps the hint right: writing a whole node sets it, inserting a key of another length
clears it, and erasing a key leaves it. An index on one integer column has keys of one length (a
tag, 8 bytes, then the row ID), so all its nodes have the hint. MapSQL 2.x left these bytes at 0
and wouldn't keep the hint when changing a node, which is why opening a file marks its catalog as
version 4, which 2.x refuses.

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

## Later decisions

Reviewed and accepted on 2026-12-26.

Made while building Part 9.

| Decision | Alternatives | Why |
|---|---|---|
| A write-ahead log of whole pages, SQLite's design | A rollback journal; a log of row changes (ARIES) | Readers never wait for the writer, a commit is one sequential write and one sync, and every layer above (tables, B+trees, hash indexes, the catalog) is covered without knowing about it |
| Each connection has its own cache, and the pages another connection commits are dropped from it when its next transaction begins | One cache shared by every connection, with versions of pages in it | Each cache only ever holds one version of a page, so the buffer pool stays simple; the cost is memory per connection, taken only as pages are used |
| Frames are checked with a chain of CRC-32C checksums and a 64-bit salt | SQLite's pair of 32-bit checksums | CRC-32C is already every page's checksum; the chain catches torn and stale frames, and the salt catches frames from before the log last started over |
| The log starts over without being truncated: the new header is synced before any frame goes after it | Truncate it, as long as the truncation is synced | A crash in the middle of truncating could leave part of the old log looking valid, and recovery would copy an old prefix over newer pages; the pager's model test found exactly that |
| Recovery copies the committed frames into the database file at once, so an open database starts with an empty log | Leave them in the log for readers | Simpler: the in-memory index only ever describes frames written since the database was opened |
| A checkpoint starts when a commit leaves 1,000 frames in the log | A size in bytes; checkpoints on a timer | SQLite's default; small enough to bound recovery, large enough to batch the copying |
| An I/O error while committing stops the database until it is reopened | Retry the sync | After a failed sync the disk's state is unknown (Linux may even forget the error); only recovery can tell whether the commit happened |
| The file header's reserved field at offset 52 holds a random database ID, and a log whose ID differs is ignored | Trust whatever log is beside the file | A log left from another database (a file deleted and made again) is never applied |
| Undo for savepoints is a list in memory: a page's bytes when it was changed in the cache, otherwise which frame held it | Write every changed page to the log at each savepoint | Statements inside a transaction each get a savepoint, so it must cost almost nothing when nothing fails |

