# Profiling

How MapSQL's performance is measured from the inside: which tools, what they count, and how to
read them. The tools are in [`tools/perf/`](https://github.com/Once-1296/Custom_SQL_Journey/tree/main/tools/perf),
and their README has the commands.

## Three kinds of number

**Timings** come from `mapsql_bench`, the master benchmark, which runs the same workloads on
MapSQL, SQLite, and (built with the `bench` preset) DuckDB and PostgreSQL. They say how fast, but
vary from run to run: repeated queries by a few percent, single bulk loads and deletes by up to
ten.

**Profiles** come from `perf record` on `mapsql_profile`, a driver that loads a table once and
then loops one workload, so that the profile holds that workload and nothing else. They say where
the time goes, by function and by call stack.

**Instruction counts** come from Cachegrind, also on `mapsql_profile`. They say how much work one
operation is, and they are the same on every run: `instructions.py` runs each workload with no
iterations and with N, and the difference over N is one operation. CI fails a change that makes
any workload more than 3% more expensive.

Instructions are the number v3 is steered by. The profiles of 2.2 showed that MapSQL's
instructions per cycle are as good as SQLite's or better; where it is slower, it executes more
instructions: 4× as many for a key lookup, 5× for a prepare, 18× for an update.

## Reading a profile

`fold.py` charges every sample to the function it was in, then groups functions into subsystems:

| Subsystem | What it covers |
|---|---|
| allocator | glibc's malloc and free, `operator new` and `delete` |
| libc memcpy/memcmp/memset | copying, comparing and clearing memory, wherever it's called from |
| page checksums | CRC32C over each page read from the file or written to it |
| buffer pool, pager, WAL | finding, pinning and evicting pages, logging changes |
| index search | B+tree, hash and zone-map lookups, key encoding |
| table storage, records | row groups, slotted pages, column pages, decoding values |
| executor, vectors, expressions | operators, vectors, expression evaluation, constraint checks |
| parser, binder, planner | lexing, the syntax tree, binding and planning |

Two things to keep in mind:

- Samples are user space only (`perf_event_paranoid` 2 allows no more without root). Time in the
  kernel shows in the driver's `usage:` line, and the syscalls behind it in `count_syscalls.c`'s.
- glibc's own functions have no frame pointers, so a stack that ends in `memcmp` may be missing
  the function that called it; the one above it is still there.

## The 2.2 baseline

At a million rows, MapSQL 2.2 against SQLite 3.55 (both with a 64 MiB cache):

| Workload | MapSQL ÷ SQLite (throughput) | Instructions per operation, MapSQL ÷ SQLite |
|---|---:|---:|
| Lookup by primary key | 0.58 (row), 0.93 (column) | 4.2× |
| Count through a secondary index | 0.43 | 4.1× |
| Range of 100 keys | 0.22 | 5.2× |
| Update by key | 0.18 | 17.8× |
| Prepare and run a new statement | 0.28 | 5.3× |
| Bulk load in batches | 0.41 | 2.9× |
| Aggregate by group (column) | 7.7 | 0.18× |
| Unindexed scan (column) | 8.1 | 0.28× |

What the profiles pointed at, in the order v3 takes them:

- After a large transaction, every later statement cleared hash maps whose bucket arrays had grown
  to millions of entries: lookups ran 5× slower until the database was reopened.
- An update appended a new row, deleted the old one, and removed and re-added every index entry,
  even when no indexed column changed.
- A range scan through an index fetched each row separately, finding and pinning its page again.
- glibc's malloc and free took 10–30% of most workloads; the syscall wrappers took under 2%.
- CRC32C ran as one serial stream of `crc32` instructions, a third of what the processor can do.
- The page table was a `std::unordered_map`, a node per page.
- Preparing a statement built the lossless syntax tree in full, which only tools and diagnostics
  need.
- On the column layout, grouping and filtering compared strings where dictionary codes would do.
