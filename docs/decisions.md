# Decisions

MapSQL was built in parts, and every choice with a real alternative was written down with the
alternatives and the reason, then reviewed. The user (the project's author) accepted the early
ones as each part was checked in, and every later one on 2026-12-26, except those made after
that: for the 2.0 release ([at the end](#made-for-the-release)), in Part 12 (the
[roadmap's table](https://github.com/Once-1296/Custom_SQL_Journey/blob/v2.2.0/ROADMAP.md)) and
in Part 13 ([below](#made-in-part-13)), which wait for review. Each chapter keeps its own table
at its end; this page is the map.

## The big ones

| Decision | Why |
|---|---|
| **Layout maps**: each table's physical layout is chosen by a small JSON file, while queries stay plain SQL | MapSQL's reason to exist: store a table for the queries it gets, without changing the queries |
| **Embedded and client–server from one C API** | Every binding gets both modes from one wrapper |
| **Standard SQL plus a scripting layer** | Logic can live next to the data, without a second language |
| **No dependencies in the core**; SQLite only in the tests | Easy to embed anywhere (one file: the amalgamation); SQLite as an oracle for 18 million random queries |
| **LLVM-style RTTI, CRTP, a red-green syntax tree, a Pratt parser** | Fast, precise, and errors that point at the exact place |
| **A vectorized Volcano executor** | Batches of column vectors make scans and aggregates fast |
| **Serializable isolation: one writer, snapshot readers** | Simple to reason about; readers never wait |
| **A page-level write-ahead log, SQLite's design** | Atomic and durable commits that every layer gets for free |
| **In-house encryption (Noise NX, X25519, ChaCha20-Poly1305)** | Real network security without a TLS dependency |

## By chapter

| Chapter | Decisions about |
|---|---|
| [Lexical structure](reference/lexical-structure.md#decisions) | tokens, `^` and `**`, quoting |
| [Expressions](reference/expressions.md#decisions) | precedence, operators |
| [Types and values](reference/types.md#decisions) | types, NULL, conversions, number printing, exact DECIMALs |
| [Functions](reference/functions.md) | built-in functions and aggregates (table at the end) |
| [Statements](reference/statements.md#decisions) | the grammar, queries, constraints, views, scripting, indexes, transactions, privileges |
| [Layout maps](reference/layouts.md#decisions) | the JSON format, encodings, indexes in layouts |
| [C API](reference/c-api.md) | the API's shape and value conversions |
| [Bindings](reference/bindings.md#decisions) | each language's types, errors and transactions |
| [Server](reference/server.md#decisions) | encryption, logins, limits, superusers |
| [Storage format](internals/storage.md#decisions) | pages, checksums, the buffer pool, the write-ahead log |

## Made for the release

Made in Part 11, after the review; each has its reason, and stays open to change.

| Decision | Alternatives | Why |
|---|---|---|
| The transaction helpers' choices | | In the [bindings chapter](reference/bindings.md#decisions), "Made while adding the transaction helpers" |
| Commits sync with `fdatasync` on Linux | `fsync` | As durable for the log (whose size it syncs), and what SQLite does; commits up to twice as fast |
| CRC-32C uses the CPU's instruction where x86-64 has SSE 4.2, checked at run time | Tables only; or require SSE 4.2 at build time | Several times faster on every page read; one binary still runs on any x86-64, and other CPUs keep the tables |
| Each connection caches 64 parse trees, by SQL text | No cache; a prepared-plan cache | Parsing was most of a lookup's time; plans depend on the schema and privileges, so caching them needs invalidation that parse trees don't |
| A finished row group keeps a directory of its pages in memory, made on first lookup | Store it in the file | Only full row groups get one and rows are only ever appended, so it never goes stale, and the file format stays the same |
| The release is a Linux x86-64 bundle, the amalgamation and the examples, from a release branch and tag; `main` keeps v1 | Packages in each registry; merge to `main` | What could be built and checked here; packages are a step of their own (see the roadmap) |
| The site is versioned with `mike`: 2.0 at `/2.0/` and `/latest/`, v1's site kept at the root | Replace the v1 site | v1 is finished and linked from elsewhere |

## Made in Part 13

Packages, platforms, batches in every binding, and group commit (2.2.0), pending review:

| Chapter | Decisions about |
|---|---|
| [Bindings](reference/bindings.md#decisions-pending-review-part-13) | packages built from the amalgamation, wheels, the npm addons, the Go module path and build tags, Rust's `bundled` feature, batches in Go, `mapsql_reset` and batches, one version everywhere |
| [Server](reference/server.md#decisions-pending-review-part-13) | group commit by rounds, holding every answer for the sync, what a failed sync does, the Batch message and the features word |

| Decision | Instead of | Why |
|---|---|---|
| The site's root opens `/latest/`; v1's site, rebuilt with the version picker, is `/1.0/`, and its old pages redirect there | Keep v1 at the root (Part 11) | From the root nothing led to 2.x; now every version is one picker away, and old links still land |

## Made in v3

The plan's decisions were accepted on 2026-12-28 and are in the roadmap's v3 section. These were
made while building it, pending review:

| Part | Decision | Instead of | Why |
|---|---|---|---|
| 2 | A map of pages kept per transaction or statement is replaced, not cleared, once it has more than 64 buckets | `clear()` | `clear()` zeroes every bucket even of an empty map; after a million-row load every later statement paid for a million buckets, and lookups ran at a fifth of their speed |
| 2 | CRC32C in blocks of three 680-byte lanes, joined with shift tables made at first use | One stream; PCLMUL folding | The crc32 instruction waits three cycles for its predecessor; three lanes keep it busy, and the tables need no instructions beyond SSE 4.2's |
| 2 | The buffer pool's page table is an open-addressing array, twice the frame count, with backward-shift deletion | `std::unordered_map` | A node per page meant a pointer chase per lookup and a malloc per miss; the array never grows because the pool never holds more pages than frames |
| 2 | A B+tree node records in its reserved header bytes that all its keys have one length; such nodes are binary-searched | Walking every node; a new node format | Integer keys all have one length, and 2.x nodes (hint 0) are still walked, so no file needs rewriting |
| 2 | Opening a file marks its catalog as version 4, so MapSQL 2.x refuses it afterwards | Hints only in trees made by 3.0 | 2.x would change a node without keeping its hint; 2.1 did the same for compact records |
| 2 | Aggregates and sorts start over for another run of a kept plan, keeping their evaluators; aggregates add a whole batch per aggregate | Building them per run; row by row | A count through an index spent a sixth of its time building operators, and the per-row call stopped the compiler inlining the update |
| 3 | An UPDATE that changes no column of a B+tree or hash index changes the row where it is, keeping its ID, when the new values fit: a row-format record in its page, fixed-size plain values in a column page; zone maps only widen | Always deleting and appending (2.x) | 40% of an update was index entries removed and added again for keys that didn't change, and the row written twice |
| 3 | Whether it fits is decided before anything is written (a new record is encoded first, its overflow chains freed again if any group can't take its values) | Trying group by group | A hybrid layout's groups change together or not at all, so a failure needs no undoing |
| 3 | A row-format record that grows past its page's free space moves the row, as before | Leaving room in each page (a fill factor) | Appends fill pages; growing values are rarer than changed numbers and flags, and a fill factor would cost every table space |
| 3 | The UPDATE's plan carries the columns its SET assigns; constraints whose key columns it doesn't assign skip the index lookup for a duplicate, and the table needn't read the old row | Comparing each new row with the stored one | Every other column of the new row is the stored value by construction; only a foreign key's action, which may change other columns, falls back to comparing |
| 3 | Records are encoded into a buffer the table keeps, and a group holding every column in order takes the row as it is | A fresh buffer and a copy of the values per row | Inserts spent a tenth of their instructions on these copies |
| 4 | `Status` is one pointer, null when OK, to a heap record of code, message and place | Code, message and place inline (56 bytes) | Nearly every function returns a Status, nearly always OK: making, moving and testing one is now a pointer's work. An error costs an allocation, and errors are rare by comparison |
| 4 | Scans through an index read their rows a batch at a time straight into vectors (`TableStore::GetInto`), keeping each group's page while consecutive rows share it | A `Get` per row into a row of Values | A range of 100 keys had found, pinned and decoded its page again for every row: 78% fewer instructions per range |
| 4 | `MAPSQL_ALWAYS_INLINE`, `MAPSQL_LIKELY` and `MAPSQL_UNLIKELY` (`common/hot.h`), each use backed by a measurement | No annotations; many | A helper called per value in a scan stopped being inlined when it got a second caller, costing a row scan 15% |
| 4 | No scan-resistant cache yet | A ring of frames for scans | A ring keeps lookups' pages, but a repeated scan of a column that fits the cache would then be read from the file every time; PostgreSQL limits its ring to tables over a quarter of the cache, which needs table sizes the store doesn't track. No workload measured needs it |
| 4 | Values keep their bytes in `std::string` | 22 bytes inline | The workloads' texts are short (fit `std::string`'s 15 bytes) or longer than 22 (notes, details); allocations were taken out of the hot paths instead |
| 5 | Preparing a statement parses it into the connection's parse cache, embedded and in the server, so its first run finds the tree | Parsing to find the parameters, then again to run | Every new statement was parsed twice: a fifth of preparing and running it |
| 5 | The green tree's tokens are separate objects; identical ones are no longer shared (Part 1's choice) | Hash-consing tokens | The hash table lookup per token, with a node allocated per distinct token, cost a tenth of preparing a statement, and its nodes outweighed the bytes sharing saved |
| 5 | The syntax tree stays lossless, red nodes and all, for every statement | A separate lean parse to an AST for prepares | The binder reads typed views over red nodes; a second AST would double the parser to save the red tree's 4% |
| 6 | A GROUP BY of one column finds groups in a table of its own: open addressing on a hash of the value, a string compared with the group's own copy | The AppendKey string per row in an `unordered_map` | Two thirds of a GROUP BY went to building and looking up those strings |
| 6 | Strings compare once per row (and equality by length first); short ones without calling memcmp | `x < y` then `y < x` | Each comparison cost up to two memcmp calls |
| 6 | Big full scans under an aggregate run on several threads (`threads`, one per core by default), in chunks of 8 row groups, each aggregated apart and merged in chunk order | One thread; partials per thread | Merging in chunk order keeps groups in scan order and exact aggregates exact whatever the thread count; per-thread partials would depend on it |
| 6 | REAL and DOUBLE sums and averages are added chunk by chunk when a scan runs in parallel, and can differ from a one-thread scan's in the last bits | Always one thread for them; an exact summation | The benchmark's GROUP BY sums DOUBLEs; DuckDB and PostgreSQL add in parallel the same way. `?threads=1` keeps 2.x's results to the bit |
| 6 | A worker that meets an error gives the scan back to the connection's thread, which runs it as before | Reporting the worker's error | An integer sum's overflow and its message are then exactly a one-thread scan's |
| 6 | `Status` owns a plain pointer, tested inline and freed out of line | A `std::unique_ptr` | GCC 14 called the `unique_ptr`'s destructor, and every `Result`'s variant reset, out of line: two calls per row read, +3.9% instructions on row scans in CI. GCC 16 inlined them, so only CI's count showed it |
| 7 | A B+tree whose keys end with their values (every index's: the key, then the row ID) doesn't store the value again; a flag in each node's header byte 13 says so | Prefix-compressed leaves; varint row IDs | The row ID was stored twice in every entry: dropping the copy takes 8 of a BIGINT index's 27 bytes per entry (a million-row table with three indexes, 204 MB → 183 MB) and keeps entries at a fixed stride, which the binary search needs. 2.x trees keep their values and open as before |
| 7 | Functions and data in sections of their own; the shared library linked with `--gc-sections` (`-dead_strip` on macOS) | Link-time optimisation | 5% off the library, with no effect on code that is kept. LTO also inlines across files, which changes speed and needs its own measurement |
| 7 | `MAPSQL_OMIT_NETWORK` builds MapSQL without the server, `mapsql://` connections, the wire protocol and Noise's cryptography. The C API keeps every function, and the network's functions answer `MAPSQL_NOT_SUPPORTED` | A separate embedded library; leaving the functions out | Programs and bindings link either build unchanged. The embedded-only library is 12% smaller and has no network code to audit, and CI builds and tests it. The amalgamation stays whole, since the packages need the network |
| 7 | Dictionaries stay opt-in per column | Choosing a dictionary per page by default for low-cardinality text | A dictionary page can't take an append in place, so column-layout inserts would slow down, and nothing reads codes yet: the default would trade insert speed for space alone. It belongs with dictionary codes in filters and GROUP BY, measured together |
| 6 | The workers read through the connection's cache, its fetches and releases under a mutex while they run; the page store already serializes reads | A cache per worker; latch-free frames | No copy of the cache per thread, and no change to how pages are evicted |
| 6 | Only scans of narrow column-format groups (a column or two each) are split | Row and PAX scans too, on fewer threads | A row group of a row-format or PAX group is many pages, each through the shared cache's mutex: 125-byte rows gained 1.6x on 4 threads, 1 KB rows lost 37%, PAX lost too |
| 6 | No parallel scan through an index or a zone map, inside a writing transaction, or with subqueries, functions, routines or DISTINCT | Wider eligibility | Those leave few rows to read, write pages, or run code that isn't safe off the connection's thread |
| 6 | A zone map's query bounds are encoded once per scan | Encoding them per row group | Two strings were built for each of a big table's row groups on every query |
| 6 | Dictionary codes in filters and GROUP BY wait for Part 7's default dictionaries | Now | No benchmark table is dictionary-encoded yet, so codes would only add a path no workload takes |
| 8 | What a statement's run needs (its batches, key values, found row IDs, the rows an UPDATE writes, a table's fetch plan, row-group header and record buffers) is kept by the operator, table store or session that uses it, and cleared and filled again on the next run | A per-statement arena; MapSQL's own `operator new`; jemalloc | The allocations were standard containers owned by long-lived objects, rebuilt on every run of a kept plan: keeping them removes the allocation, its copy and its setup, which an arena would not (and an arena needs allocator-aware containers throughout). Replacing `operator new` would take over the host program's allocator. Allocations per operation: a key lookup 23 → 5, an index lookup 30 → 6, a range 60 → 11, an update 128 → 15, a column-layout insert 88 → 20 per row |
| 8 | Kept buffers stay with a kept plan while its statement is cached: at most a batch (2,048 rows) per operator | Freeing them after each run | A prepared statement runs again and again; freeing would bring every allocation back. A connection keeps at most 64 statements (`ParseCache`), and a prepared statement its own |
| 8 | An INSERT, UPDATE or DELETE without RETURNING hands on only how many rows it changed (`PhysicalOperator::OnlyCounted`) | Its rows, which the session only counted | Copying every column of the changed rows to be counted was a third of an update's allocations |
| 8 | A materialized result that fits one batch goes out by swapping chunks, not copying them (`RowEmitter::SwapIn`) | `Identity()` order and a gather of every row | An aggregate's one row, or a RETURNING's rows, were copied once more on their way out |
| 8 | `FunctionRef` (`common/function_ref.h`) for a callable passed down a call and not kept | `std::function` | A `std::function` allocates for a lambda with more than two pointers' worth of captures; a reference to the caller's lambda never does. Used where a statement's run passed one |
| 8 | No Linux-specific I/O backend | `pwritev` for a commit's frames, `copy_file_range` for checkpoints, io_uring | Measured: a commit is one `fdatasync` and three writes (frames are one `pwrite` each), already 2.2× SQLite's commit rate; bulk loads spend 3–10% of their time in the kernel, on page writes that must happen. Merging writes would save under 1% of a commit and a few percent of a load, for a second I/O path to maintain. The portable `File` stays the only one |
| 8 | Query results stay vectors of Values (`StatementResult`) | A columnar result | Its rows, names and types are 4–5 of the allocations a lookup has left, but the C API, the server's protocol and the bindings read it: a change for its own part |
| 8 | The log's frames wait in memory and go to the file together (up to 64), through the portable `File`; the frames before a commit mark are written first, on their own | One `pwrite` per frame; or the commit frame in the same write as the frames before it | One write instead of dozens cuts a bulk load's kernel time by about a third (200,000 rows: 0.032–0.048 s → 0.022–0.027 s). A write holding the commit mark that fails may still have put the mark on disk, which stops the database; writing the earlier frames first keeps their failure an ordinary one that `Commit` can try again |
| 8 | A checkpoint writes each run of consecutive pages in one write, as the log has them (their checksums were checked on reading them) | One write per page, setting each checksum again | Fewer system calls, and no second CRC per page |
| 8 | Filters narrow a kept `Selection` in place; a selection of all rows stays one while every row passes | A new row list per filter per batch | Two allocations a range lookup, and no list or copy at all when every row passes: index lookups −3%, ranges −2%, windows −1% to −2% (instructions, GCC 14) |
| 8 | An UPDATE that assigns no column of a key, on a table whose only constraints are PRIMARY KEY and UNIQUE, checks only each row's own values | The full check (the statement's changes in maps, each key looked up) | Each row keeps a key no other row holds, which is what the full check concludes too; a foreign key can only refer to a key, so no other table is affected. Updates −10% to −11% (instructions, GCC 14) |
| 8 | Results are not recycled from run to run | Handing the last `StatementResult` back to the kept plan to fill again | Tried: a lookup's allocations fell from 5 to 0, but its instructions only 0.03%, and updates, loads and prepares rose 1.5–2% for the bookkeeping |
| 9 | The real-data benchmark (`tools/perf/realdata/`) loads each engine through its own bulk path (MapSQL's batches, SQLite's prepared INSERT, DuckDB's appender, PostgreSQL's COPY) from one set of files in PostgreSQL's COPY text format, and runs each query in a process of its own with a timeout | One loader for all (INSERT statements); every query in one process | Each engine as its users load it. MapSQL has no statement timeout, so a query that runs for hours (TPC-H Q21) has to be stopped from outside |
| 9 | SQLite is the reference for the answers; numbers agree to a millionth of their size | Exact equality; DuckDB as the reference | MapSQL's tests already compare with SQLite. Sums of DECIMALs are doubles in SQLite and DuckDB, and MapSQL's avg and division of DECIMALs keep 6 digits after the point (TPC-H Q1, Q14), so exact equality fails on rounding, not on wrong answers |
| 9 | TPC-H's queries are DuckDB's text at the validation parameters with four mechanical changes: `{{date:…}}` and `{{year:…}}` templates the driver spells per engine, `substr` for `SUBSTRING(x FROM a FOR b)`, and Q13's derived-table column list as an AS | Hand-written dialects per engine; leaving the queries MapSQL can't parse out | The same text everywhere except where an engine can't spell it: MapSQL has no EXTRACT or INTERVAL, SQLite no dates, and neither takes a column list after a derived table's name |
| 9 | Super User's dates stay ISO text; TPC-H's are DATE (text in SQLite) | DATE or TIMESTAMP everywhere | The dump's dates have milliseconds and a T, which every engine sorts and compares the same as text; TPC-H's queries compare dates, which is what the DATE type is for |
| 9 | Every engine gets a 4 GiB cache (MapSQL `cache_pages`, SQLite `cache_size`, PostgreSQL `shared_buffers`; DuckDB manages its own) | The defaults (64 MiB in MapSQL and SQLite) | 10 GB datasets: with the defaults the engines with small caches measure the operating system's page cache |
| 9 | A DECIMAL bound from text (`mapsql_bind_typed`, so every binding's decimals) is DECIMAL(18, the scale written) | Its own digits' precision (`"12.30"` DECIMAL(4, 2)) | A batch's rows of `17.00` and `33078.94` had different types, so each row was bound and planned again: TPC-H's lineitem loaded at 98k rows/s, now 196k. An integer already binds as BIGINT whatever its size |
| 9 | A condition every branch of an OR has is taken out of the OR as a condition of its own (`(a AND b) OR (a AND c)` is `a AND (b OR c)`; `x = y` matches `y = x`) | Leaving ORs whole | TPC-H Q19 repeats its join key in each of three branches: inside the OR the join paired every row with every row (13 s at scale 0.01, 1,100× SQLite); taken out, the join matches by key (0.012 s). It holds in three-valued logic, and MapSQL has no functions whose result changes from call to call |
| 9 | The Python binding describes a statement's columns once while they stay the same, binds a tuple or list without the Mapping check, and `fetchall` steps directly; the Node addon gives the same columns array again while the names and types are the same, and `all()` loops instead of using a generator | Moving the DB-API into C | Per lookup: Python 4.92 → 3.62 µs (sqlite3 3.6), Node 5.3 → 2.68 µs (better-sqlite3 2.3); queries of 20 rows are now faster than both. `columns()` cost as much as running the statement |
| 9.5 | A correlated `[NOT] EXISTS` that is a conjunct of a WHERE becomes a semi (anti) join on the conjuncts of its WHERE that read the outer row; a correlated scalar aggregate whose correlation is only `inner = outer` equalities becomes a LEFT JOIN with the aggregate grouped by the inner keys | Running the subquery for every outer row; a general unnesting (any correlation, through any operator) | Six of TPC-H's queries ran the subquery per row and didn't finish in 5 minutes at scale 10. These two forms are what real queries write; the rest still run per row, as before. `count`, which gives 0 rather than NULL for no rows, and changes whose input is read by position (DELETE, UPDATE, DISTINCT) keep the subquery |
| 9.5 | Inner and cross joins are ordered from estimates: each table's row count, a fixed share per kind of filter, and for an equality the row count of a table whose unique key it covers; greedily from each input in turn, the cheapest kept, and the written order when it is as cheap or the tables total under 1,000 rows | The FROM order; statistics of distinct values (ANALYZE); exhaustive search | Q8 and Q9 crossed whole tables in FROM order. Row counts are known exactly and unique keys say how foreign-key joins fan out; without distinct counts, a join of two non-unique columns is assumed to multiply rows (Q5's customer-to-supplier by nation did, 12M pairs). Small tables keep the written order so EXPLAIN stays predictable |
| 9.5 | The smaller side of a hash join is hashed: inner joins swap sides, a LEFT JOIN with a small left side becomes a RIGHT JOIN, and a semi or anti join with a small left side hashes the left (`HASHING LEFT` in EXPLAIN) | Always hashing the right side | Q4 hashed 38M lineitems to find 570k orders |
| 9.5 | A hash join's table is a chained array (a hash per row, a head per bucket, a next per row), probed a batch of left rows at a time, the rest of the condition run once per batch of pairs | `unordered_map<string, vector<row>>` probed row by row | The map built a string key per row and a vector per key; probing made new vectors for every left row |
| 9.5 | Equal hash keys decide a match without evaluating `=` again, except for REAL and DOUBLE | Evaluating the whole condition on every pair | Key equality is value equality for integers, DECIMALs of one scale, text and dates; floats have NaN |
| 9.5 | Sums of DECIMALs are DECIMAL(38, s), added in 128 bits; arithmetic with such a wide DECIMAL is wide; CAST can make one; columns still hold at most 18 digits | Overflow errors at 18 digits (2.x); 128-bit storage | TPC-H Q1 and Q11 failed at scale 10. Only computed values need the range, and keeping columns 64-bit keeps every storage format as it is. A wide value is 16 bytes ordered like its number (sign bit flipped, big-endian), held where text is, so sorting, grouping and joining need no new code |
| 9.5 | A sum or average of DECIMALs no longer fails when a running total passes 18 digits and the final one doesn't | Failing where a one-thread sum overflowed | 128 bits can't overflow while adding 64-bit values; only the result's 38 digits can |
| 9.5 | The built-in scalar functions take DECIMALs of up to 18 digits; a wide argument is converted (and fails if its value needs more) | Wide versions of every function | `round(sum(x), 2)` works whenever the sum fits 18 digits, which is nearly always |
| 9.5 | Under a parallel aggregate, the filters, projections and hash-join probes between it and its scan run on every worker (a copy each, probing the one table); a join's build side is read in parallel the same way when it is such a pipeline; matches of build rows are marked with relaxed atomic stores and what they decide (RIGHT, FULL, semi and anti joins hashing the left) comes out after the workers, as the last chunk | Parallel scans only directly under an aggregate (Part 6); a partitioned hash table | Every TPC-H query is an aggregate over joins, and PostgreSQL at 16 cores was 5–10× faster. Chunks keep their order, so results are a one-thread run's. Building the table stays on one thread |
| 9.5 | The built-in scalar functions run on worker threads | Keeping functions off them (Part 6) | Each is a kernel of its arguments alone; Q9's `substr` kept its whole pipeline on one thread |
| 9.5 | An OR whose every branch has conditions on one table also gives that table the OR of them alone | Leaving the OR for after the join | Q7's `(n1 = 'FRANCE' AND n2 = 'GERMANY') OR (...)` lets both nation scans filter first: 0.92 s → 0.24 s at scale 1 |

The [roadmap](https://github.com/Once-1296/Custom_SQL_Journey/blob/v2.2.0/ROADMAP.md) has the
project-wide decisions and what each part delivered.
