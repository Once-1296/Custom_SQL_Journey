# Handoff: MapSQL 3.0.0 released (v3 done); next is v4.0 (plans/v4.0.md)

This guide is for an agent resuming work with no memory of earlier sessions. **MapSQL 3.0.0 is
released** (2027-01-01): the v3 speed work, sessions A to E, is done; sections v3 below record how
(v3.8i is the last session), and sections 1-12 describe v2's architecture, still the reference for
how the code fits together. **What comes next is v4.0, planned in `plans/v4.0.md`** (AI-era data,
the commit path, the server's concurrency, everything v3 left open). Nothing in it is approved:
plan each part with the user first. **The prompt for the next session is at the very end of this
file.**

Branches since 3.0.0: `main` is 3.0.0 without the working notes (no HANDOFF.md, ROADMAP.md,
RESUME.md, dashboard); this file lives on `v3/part_10` and `releases/v_3_0_0` (tag `v3.0.0`). v1
(`bsql`) is on `bsql-archive`.

---

## v3. Where the work stands (read first)

### v3.0 The goals: what MapSQL must win, match and may concede (the user, 2026-12-29)

After Part 9's TPC-H run (DuckDB and PostgreSQL faster almost everywhere, MapSQL failing half the
queries) the user set the target for v3 and after. Across the couple of dozen metrics we compare
(the synthetic suites' ~27 workloads, TPC-H's 22, Super User's 16, the bindings', instructions,
footprint), MapSQL should be:

1. **Faster than every rival setting** (SQLite; DuckDB and PostgreSQL at 1 and 16 cores; each
   language's SQLite library) **on a subset tied to two kinds of large-scale database**:
   - **social-media-style applications** (the kind of app that won't die): profiles, posts,
     feeds over a follow graph, comment threads, likes and counters, trending tags,
     notifications, many concurrent writers. **For v3.0** (Part 9.6).
   - **AI-era data** (what LLM-based software stores): embeddings with similarity search,
     RAG chunks with metadata filters and hybrid (vector + text) search, agent memory and
     conversation logs. **For v3.1**, after the release (v3.8d); the user's choice.
   Winning one is already worth it; both is the aim.
2. **Comparable on the general rest**: **within 2× of the best of SQLite and PostgreSQL at the
   same core count**, and every query finishes (TPC-H's 22 included). The user's choice; it
   matches their original v3 goal ("within 2× of SQLite").
3. **May concede niche places**: DuckDB-style warehouse analytics (big scans and joins at 16
   cores, where DuckDB is a vectorized specialist). Say so plainly in the docs.

Also tracked every part from now on (the user's request):

- **Security**: each part notes what its change exposes (section 11's style), fuzzes any new
  parser or input format, and Part 10 reviews everything v3 changed. Known gap found by Part 9:
  **no statement timeout or interrupt** (a runaway query holds a server; the benchmark had to
  kill processes from outside): add `mapsql_interrupt`, a per-statement time limit and the
  server using both (Part 10 at the latest).
- **Ease of use**: keep each binding a drop-in for its language's SQLite library (DB-API,
  better-sqlite3's shape, `database/sql`, rusqlite's), error messages that say what to do, a
  one-command install, time to a first query. Note anything a part makes harder.
- **Linux first, the others working**: most servers run Linux, so Linux-specific paths are
  welcome where they pay (the user, 2026-12-29), with portable fallbacks and Windows and macOS
  still in CI. Part 8 measured the general case and built nothing (decisions: a commit is one
  `fdatasync`; the kernel is 3–10% of a load). Revisit for the targets: commit-heavy social
  writes (WAL preallocation with `fallocate`, one write-and-sync per commit with `pwritev2`
  `RWF_DSYNC`, maybe `io_uring` for group commit), scans bigger than memory (`io_uring` or
  `posix_fadvise` read-ahead), big caches (huge pages). Each only when a gate shows it.

**The scoreboard today** (Part 9's numbers; v3.8 has them all):

| Group | Measured? | MapSQL now | Plan |
|---|---|---|---|
| Social / OLTP (Super User, synthetic OLTP) | partly: no follow-graph feed, no concurrent writers, no counters under contention | wins against DuckDB (lookups 150–800×, updates 35–43×) and PostgreSQL (lookups 4–14×); level with SQLite on lookups, ahead on updates and commits; **behind SQLite on top-N** (ORDER BY ... LIMIT, 4.5×), **joins** (1.7–3.3×) and **bulk loads** (2–4.6×) | Part 9.6 |
| AI-era data | **no** (no VECTOR type, no ANN index, no full text); only time series (agent logs) | time series: wins against SQLite and PostgreSQL, loses DuckDB on reports | v3.1 (v3.8d) |
| General analytics (TPC-H SF10) | yes | after Part 9.5 and session B: all 22 finish and match, all within 2× of the best of SQLite and PostgreSQL at the same core count (v3.8e, v3.8f); DuckDB 5–20× faster (conceded) | done; confirm in the gate |
| Bindings | yes | ahead of the language's SQLite in Python, Go, Rust, C++; Node lookups 7% behind | keep; fix Node in 9.6 if cheap |
| Linux-specific I/O | measured once (Part 8) | portable only | Part 9.6 (commit path), v3.1 (scans) |
| Security / ease of use | security: section 11, Part 10 planned; ease of use: not tracked | no statement timeout | every part; Part 10 |

### v3.1 Resume in this order (sessions; re-planned 2026-12-30)

The user asked (2026-12-30) for the rest of v3 to be done in five sessions, A to E, to keep each
one's context small; the plan and the long runs are in `ROADMAP.md` ("The rest of v3, in
sessions"). **Session A is done** (v3.8e). Each session ends by committing, updating this file
and its prompt, and appending its fixes and major changes to `tools/perf/dashboard/changes.json`.

0. **Restart the sleep blocker** if it isn't running (`systemd-inhibit --list` shows "MapSQL v3
   parts 1-10"): `systemd-inhibit --what=sleep:idle:handle-lid-switch --who="Claude Code"
   --why="MapSQL v3 parts 1-10" --mode=block sleep infinity` in the background. Keep it until
   session E (the user: until 3.0 is released and the v3.1 handoff written). Run `git worktree
   prune`.
1. **Session B: finish Part 9.6** (v3.8c, and v3.8e's list of what is left). Branch
   `v3/part_9_6` (made at the end of session A from `v3/part_9_5`; 9.6's first commit is on both).
   **Session B's first part stopped at a checkpoint on the user's request (v3.8f)**; its
   continuation (v3.8g) did the rest of the implementation and the long runs: what is left is
   v3.8g's "Left for session B" (a quiet-machine gate, the dashboard, the push).
2. **Session C: Part 10** (v3.9), with the larger social dataset (ROADMAP item 10). **Done**
   (v3.8h): 9.6's leftovers, the time limit and interrupt, the campaigns, the security review,
   2.2.0's fixture, the 3x social set (`social3`), the gate; pushed as `v3/part_10`. Its
   "Carried to session D" list goes first in session D.
3. **Session D: the final benchmarks, the dashboard's final results and change log, the docs**
   (v3.9b), and the release plan shown to the user.
4. **Session E: the 3.0.0 release** after the user's yes (v3.9c), clean-up (v3.11), the v3.1
   handoff (v3.8d) for the user to approve.

The user's instructions for v3 (2026-12-28): do the parts in order; push for CI after parts
3, 6, 9 and 10; **just before each push, show the benchmarks actually improve**; DuckDB and
PostgreSQL as rivals at one core and at all cores; parallel scans required (done in Part 6); keep
`systemd-inhibit` running until all the work is done (v3.11). On 2026-12-29 they added: **take
small speedups (1–2%) too**, as long as they don't hurt elsewhere (prove them with Cachegrind:
wall-clock noise is 2–5%); **Part 9.5** for the planner, between 9 and 10; **the goals in
v3.0** (win social now and AI-era data in v3.1, within 2× of SQLite/PostgreSQL elsewhere,
concede warehouse analytics, track security and ease of use, Linux first) with **Part 9.6**
for social workloads; and that **v3.0 then completes**: Part 10, docs, packages re-released with
automatic publishing, the release.

### v3.2 Branches and pushing

- On GitHub now: `main`, `gh-pages`, `releases/v_1_0_2`, `releases/v_2_2_0`, `v3/part_7`
  (`5bb8c3f7`), `v3/part_8` (`d365ee58`: Part 8 `c28e9850`, the handoff `5c1fbaa5`, the
  follow-up), `v3/part_9` (Part 9's commits, then this handoff at its tip). `v3/part_6` was deleted on
  2026-12-29 (all its commits are in `v3/part_7`), leaving three v3 branches. Each part branches
  from the previous one.
- On 2026-12-28 the user had every other branch deleted, keeping **main, gh-pages and the latest
  per version (2–3 for v3)**. v1's `phase1`…`phase5` are annotated tags `archive/phase*`. Tags:
  `v1.0.2`, `v2.0.0`, `v2.1.0`, `v2.2.0`, `bindings/go/v2.2.0`.
- **Push permission**: v3 branches for CI after Part 10 (and Part 9.5, see v3.1 step 3); the
  v3.0.0 release in the final session is the user's request (v3.9c), but **show the user the
  release plan and get a yes before tagging, publishing or touching `main`**, as for 2.2.0.
  Never open PRs.
- When pushing 9.5 and 10, delete v3 branches whose commits a newer one contains, keeping 2–3
  (`git rev-list --count OLD ^NEW` must be 0). Run multi-ref git commands in **bash**, not zsh.

### v3.3 How a gate works (proving a part improves things)

Two measurements, because each misses what the other sees:

- **Instructions per operation** (exact, repeatable): `tools/perf/instructions.py --profile
  build/release/tests/mapsql_profile [--check tests/bench/instructions.json] [--json OUT]`. 18
  workloads at 20,000 rows under Cachegrind, N iterations minus 0. CI's job "Instruction counts
  (Cachegrind)" runs it with **GCC 14** and fails on +3% against the file's `gcc-14` counts; the
  `gcc-16` counts are for local runs. **Local GCC 16 can't show what GCC 14 fails to inline**:
  reproduce CI exactly with `tools/perf/ci14/run.sh check REF [PATCH]` (Docker, Ubuntu 24.04,
  g++-14, Valgrind; matched CI to within 0.1%), and find the function responsible with
  `tools/perf/ci14/run.sh diff OLD NEW row window 100`. (`run.sh check` gave Part 7's
  gcc-14 counts; the image `mapsql-ci14` is built; builds land in `/tmp/mapsql-ci14/`.)
- **Wall clock** (what users see): `tools/perf/bench_stages.sh OUT 2 old=PATH new=PATH` runs
  each build's `mapsql_bench` (main and time series at 1M rows, wide at 100k), interleaved,
  two rounds; compare the better round. Single runs flag many false regressions. Known noise:
  "insert, one commit for all" is **bimodal** (the same code gives ~80k or ~220k rows/s,
  depending on whether a checkpoint lands in the timed window); "update an order's status"
  (wide) swings ~2×. A workload whose rounds differ by >30% is noise unless it repeats.
- **Check every binary is what you think** before benchmarking (`ls -l` size, `git -C worktree
  log -1`): all v3 builds still print version 2.2.0. This session lost a run to a "Part 6"
  binary that was really 2.2's.
- Baselines: `build/benchdata/baseline/{main,wide,timeseries}.json` (2.2 through Part 1's
  driver, with SQLite, DuckDB 2.0.1 and PostgreSQL 18.7 at 1 and 16 cores),
  `build/benchdata/baseline/instructions-2.2.json`, `build/benchdata/parts/` (each part's own
  run: `{suite}-p{1..7}-{1,2}.json`, `{suite}-sqlite-{1,2}.json`).
- Rivals in the benchmark: configure the `bench` preset (`MAPSQL_BENCH_RIVALS=ON`; DuckDB from
  the system package, PostgreSQL via libpq in a throwaway cluster); engines `duckdb`, `duckdb-1`,
  `postgres`, `postgres-1`, `sqlite`, `sqlite-rowid`.

### v3.4 Parts done

| Part | Commit | What |
|---|---|---|
| 1 | `fcd6d816` | Profiling harness: `mapsql_profile`, `tools/perf/`, Cachegrind in CI, DuckDB and PostgreSQL in the bench |
| 2 | `1f4254f1` | Maps replaced not cleared, 3-lane CRC32C, open-addressing page table, B+tree key-length hint (catalog v4) |
| 3 | `6be5c649`, `95ca7450` | In-place UPDATE (`TableStore::Replace`), written columns in the plan, encode into a kept buffer |
| 4 | `85084588`, `271dbed9` | Batched index fetches (`GetInto`), one-pointer `Status`, `common/hot.h` |
| 5 | `2f3b3ffc` | Parse once on prepare; no token hash-consing |
| 6 | `9f3e027e`, `3ecccc70`, `4a29c980` | Parallel scans (`threads`), one-key GROUP BY table, string compare fast paths; the gate's fixes; `Status` owns a plain pointer (GCC 14 inlining, fixed CI) |
| 7 | `5bb8c3f7` (`v3/part_7`) | Index entries keep the row ID once (B+tree keyed values, 27 → 19 bytes), `--gc-sections` library, `MAPSQL_OMIT_NETWORK`; gate median 1.003 |
| 8 | `c28e9850` (`v3/part_8`) | Allocations out of the hot paths (kept buffers, counted-only DML, `RowEmitter::SwapIn`, `FunctionRef`); gate median 1.05, loads +48–64%, GCC 14 instructions −24% to −51% on lookups and updates |
| 8 (follow-up) | `d365ee58` (`v3/part_8`) | The small wins: WAL frames written together, checkpoint runs, kept selections, IsLive's buffer, UPDATEs that keep their keys skip the full check; GCC 14 updates −10%/−11%, lookups −3% |
| 9 | `965e3a9d`…`6dedfff0` (`v3/part_9`) | Real data against every rival (`tools/perf/realdata/`); text DECIMALs one type per scale (batches 2× faster); OR factoring (TPC-H Q19 1,100×); Python/Node binding costs (lookups −26%/−50%); dashboard sections; gate against Part 6: median 1.14 over 74 |

Every decision made is in `docs/decisions.md` ("Made in v3", pending the user's review) and each
part's status line is at the end of `ROADMAP.md`. Headline so far (1M rows, against 2.2):
index lookups 5–10×, ranges 3–6×, column GROUP BY ~6× (16 threads), filtered aggregate 7.7×,
updates 2–5×; every workload faster than 2.2.

**Part 7 (footprint), committed on `v3/part_7`** (2026-12-29; not pushed, goes with 8 and 9):

- B+tree leaves whose keys end with their value (every index: key + row ID) store no value
  (`BTree::Create(pager, keyed_values)`, flag bit 0 of page header byte 13, `BTree::Open` now
  returns `Result` and reads the flag from the root). Index entries 27 → 19 bytes; a 1M-row table
  with three indexes 204 MB → 183 MB. Tests in `tests/unit/index/btree_test.cpp`
  (`KeysThatHoldTheirValuesMatchAMap`, `…TakeLessRoom`, `AnOpenedTreeKnowsHowItKeepsItsValues`,
  `AKeyMustEndWithItsValueWhereKeysHoldThem`, `AnIndexKeepsEachRowIdOnce`,
  `AKeyTooShortToHoldItsValueIsDamage`, `ANodeThatDisagreesWithItsRootIsDamaged`); mutation
  checked (the one survivor, a value written into free space after an append, is harmless
  unless an append fills a page to its last byte). Docs: `docs/internals/storage.md`.
- `-ffunction-sections -fdata-sections` and `--gc-sections` (`-dead_strip` on macOS) for the
  shared library: 3,039,062 → 2,882,157 bytes of text + data (−5.2%; Part 6 = `4a29c980`).
- `MAPSQL_OMIT_NETWORK` (CMake option, preset `omit`, CI job "Linux GCC (no network)"): no server,
  `mapsql://`, protocol or Noise crypto; the C API keeps every function (`MAPSQL_NOT_SUPPORTED`,
  tested in `tests/capi/capi_test.c` under `#ifdef`); 2,671,003 bytes (−12.1%). `ParseServerKey`
  moved to `capi/uri.cpp` so URIs are checked the same. 918 tests in that build. The
  amalgamation stays whole on purpose.
- `tests/bench/instructions.json`: both compilers' counts are Part 7's (`gcc-14` from
  `tools/perf/ci14/run.sh check`, which matches CI to 0.1%), the bar for Part 8.
- `tools/perf/instructions.py --allocations` (DHAT, for Part 8; untested), `tools/perf/ci14/`
  (used for Part 7's check: works), `tools/perf/bench_stages.sh`, `tools/perf/dashboard/`.
- Decided against (in `docs/decisions.md`): default dictionaries (a dict page can't append in
  place; nothing reads codes yet), prefix compression and varints (entries must keep a fixed
  stride for the binary search).

Part 7's gate (against Part 6 at `4a29c980`): `build/benchdata/gate7/` (both interleaved, two
rounds): **median 1.003 over 74**, lookups by key +5–10%. The two outliers were noise, checked:
update by key (0.57/0.61) gave 0.97 and 1.005 over three more main-suite rounds
(`build/benchdata/ab7/upd/`; Part 6 itself ranged 19k–31k and 25k–65k rows/s; the update loop
alone is 0–6% faster in Part 7), and wide column "revenue by region" (0.92) gave 1.01 over four
rounds with the flags and 1.02 without them (`build/benchdata/ab7/wide/`: a 16-thread scan of
100k rows; Part 6 ranged 1.10–1.31e8 rows/s), so `-ffunction-sections` stays. Instructions
(GCC 14, CI's setup): index lookups −2.8%, key lookups −0.9%, batch loads −1.2%, none up >0.1%.
Tests: dev 1,011, asan and asan-clang 997, release 1,009 (before the last two B+tree tests),
omit 918, all passing.

**Found for Part 8** (resolved there: +64% against Part 7): wide, hybrid, "bulk load (one transaction)" fell ~15% in Part 6 (Part 5
39.6k rows/s; Part 6 30–34k; Part 7 33–35k) while row and column didn't move: a Part 6 change
on the hybrid write path. Look at it with Part 8's allocation counts.

### v3.5 Data and disk

- **`/mnt/test_bench`** (an internal-NVMe ext4 partition, 124 GB, ~118 GB free; the user calls
  it an external drive) is approved for v3's big data. Work only in `/mnt/test_bench/mapsql-v3/`;
  the other files there are the user's old lab experiments (leave them). The user asked for
  `/mnt/test_bench/mapsql-v3/` to be deleted when the work is done; on 2026-12-29 they chose to
  **keep it for Part 9.5 and delete it after**. What it holds is listed in v3.8.
- `/` had 75 GB free after this session cleared 4.4 GB of stale profiling data in `build/`.

### v3.6 The dashboard (filled with parts 1–8 and Part 9's real data)

- **Updated on 2026-12-29 (Part 9)**: six files (speed_parts `/_blob/9ad9ca913f250d9c12c3c729c346da9f`,
  instructions `/_blob/090e4b2ec14ddc0fa9a3006e8b06a160`, rivals `/_blob/1b4fcc5129fe4ed7be92a55087bf1783`,
  footprint `/_blob/f4cd21b3f6bbf5d4982ee653aca90c95`, realdata `/_blob/2ac5c8b633fcd2109f25670727003608`,
  bindings `/_blob/3e5343b1acd11b9f47097a61caafed81`); datasets `speed_parts`, `instructions`,
  `rivals`, `footprint` are at version 3, `realdata` and `bindings` at 1, `files/index.html` at 3.
  The headline is Part 8 against 2.2 (69 of 74 workloads ≥5% faster, median 1.59×, best 13.3×,
  instructions −35%). New sections: "On real data" (heatmaps of TPC-H and Super User, each engine
  against SQLite, ✕ for what didn't finish) and "Each binding against its language's SQLite".
  The page's own check (`data/users/me/check`) only runs when the user has the page open in a
  browser; it hadn't by the end of the session: read it first next time and fix what it reports.
- **To add Part 9's synthetic-suite rows and later parts**: Part 9's speed runs are in
  `build/benchdata/gate9/` (`*-p9-*.json`, interleaved with Part 6; check against the parts' p6
  as done for p7/p8) and its GCC 14 counts in `/tmp/mapsql-ci14/` (`run.sh check v3/part_9`:
  level with Part 8 to 0.2%). Copy them into `build/benchdata/parts/` and `ci-instructions.txt`,
  add `p9` (then `p9_5`, `p10`) to `STAGES` in `make_data.py` and `SPEED_STAGES`/`INSTR_STAGES`
  in `index.html`, move the headline, and rerun the real-data suites into
  `build/benchdata/realdata/` after Part 9.5. The upload steps are below (one call per file,
  then one ArtifactData batch with each document's `if_version`).

Earlier, for the record:


- **Filled on 2026-12-29**: four files uploaded (speed_parts `/_blob/b538e7713ce7ad50f37e37ae18931576`,
  instructions `/_blob/2a9e7e1f020d550f0eb0cdbd0cc3ba5c`, rivals `/_blob/e6699bd9743453ae9d51957f853f756c`,
  footprint `/_blob/6b30ef34037303e85a92f3c540cc633c`), then one ArtifactData batch (`dash/meta`,
  `dash/params`, `datasets/*` all version 1, `files/index.html` version 1); `data/users/me/check`
  said "passed". Its headline is Part 7 against 2.2: 64 of 74 workloads ≥5% faster, median
  1.35×, best 9.9× (PAX lookup by index), instructions −30%. Part 7's speed rows are the final
  build's (`build/benchdata/gate7` copied into `parts/`; the stale first run is in
  `parts/stale-p7/`); Part 7's instruction counts came from `tools/perf/ci14` (not pushed yet).
- **To add Part 8**: copy `build/benchdata/gate8/*-p8-*.{json,md}` into `build/benchdata/parts/`
  (gate8's p7 agrees with parts' p7? check the median as done for p6/p7: it was 1.01 for p6),
  add the `8` lines to `parts/ci-instructions.txt` from `/tmp/mapsql-ci14/5bb8c3f7-patched.json`
  (gone after a reboot: rerun `tools/perf/ci14/run.sh check v3/part_8`), add `p8` to `STAGES` in
  `make_data.py` and to `SPEED_STAGES`/`INSTR_STAGES` in `index.html`, move the headline calc
  from `p7` to `p8`, regenerate, upload the changed files (new `/_blob` URLs), and `update` each
  dataset's `source.url` and `updated` (read each first for its version; `update`, not `set`).
- **https://claude.ai/artifact/TRCYRiA7cx2eeokEuSqh1f**, "MapSQL v3 Performance", made from the
  Data artifact type (https://claude.ai/artifact/GZLZthZ2sQjn7T16skfdeF). Its content lives in the artifact's store (the
  ArtifactData tool), not in published files. The type's guide is its `SKILL.md` and
  `artifact-type/reference/*.md` (read them with the Artifact tool's `read` and `path`).
- Sources in the repo: `tools/perf/dashboard/index.html` (the page: heatmaps of each part's
  speed-up over 2.2 and of CI instruction counts per part, a dot plot against SQLite, DuckDB and
  PostgreSQL, footprint tiles; colors validated with the dataviz skill's checker, light and dark),
  `make_data.py` (builds `speed_parts`, `instructions`, `rivals`, `footprint` as `{rows, meta}`
  JSON, meta carrying the script's own text) and `test_calcs.mjs` (runs the page's `dash.calc`s
  on those files in Node). CI counts per part: `build/benchdata/parts/ci-instructions.txt`
  (from the CI logs; `6fix` is `4a29c980`'s run).
- To fill it:
  1. `python3 tools/perf/dashboard/make_data.py "$PWD" build/benchdata/parts/ci-instructions.txt
     /tmp/mapsql-dash`, then run `test_calcs.mjs` on it and look at the headline.
  2. Upload each of the four JSON files with the Artifact tool (`url` = the dashboard, `file_path`,
     `asset: true`), one call per file; each returns a `/_blob/<id>` URL.
  3. One ArtifactData `batch` to the dashboard: `dash/meta` `{title: "MapSQL v3 Performance"}`;
     `dash/params` `{suite: "main", layout: "best"}`; `datasets/<id>` for each file
     `{title, description, source: {kind: "file", url, name, format: "json"}, updated: {at:
     <ISO time now>, by: "Claude"}, fixed: true}`; `files/index.html` `{text: <index.html>}`.
  4. Read `data/users/me/check` (then `runs`, `page`) with ArtifactData `get`; fix what they
     report. Tell the user what it shows, that the footprint numbers are Part 7 in progress, and
     that "insert, one commit for all" is noisy.
  - Later parts: add `p8`, `p9`, `p10` to `STAGES` in `make_data.py` and to `SPEED_STAGES` in the
    page, and their CI counts to `ci-instructions.txt`.

### v3.7 Part 8: platform layer (committed on `v3/part_8`)

Done 2026-12-29, on `v3/part_8` (from `v3/part_7`); not pushed, goes with 7 and 9.

- **Measured first**: after parts 2–7, jemalloc made reads only 2–5% faster and updates 12%
  (`build/benchdata/ab8/malloc-ab.txt`), so the work went where allocations were per operation.
  DHAT (`instructions.py --allocations`, and the new `tools/perf/alloc_sites.py`, which prints
  each site by file and line from the prof build) found them: nearly all were containers rebuilt
  on every run of a kept plan.
- **Kept buffers**: ScanOperator's key values and found IDs (`BTreeIndex::FindInto`), the
  ProjectOperator's output (copy-assigned into kept vectors; the session's `PlanRun::batch`),
  `TableStore` fetch plan / row-group info / Replace's and appends' buffers (`ReadInfoInto`,
  `StoreInto`), ColumnPage::AppendInPlace's moves, the ChangeOperator's input, rows and IDs, the
  AggregateOperator's input, keys, arguments and result; `RowEmitter::SwapIn` swaps a result of
  one batch out instead of copying it; `ExpressionEvaluator::Reset` recursive;
  `EvaluateConstant` returns a constant or parameter directly; `PageStore::readers_` a sorted
  vector; `FunctionRef` (`common/function_ref.h`, tested) for `Session::AsOneStatement`.
- **Counted-only DML**: `PhysicalOperator::OnlyCounted()`; the session calls it on a kept root
  (and `RunPlan(..., only_counted)`) when the statement returns no rows.
- Allocations per operation (row): key lookup 23 → 5, index 30 → 6, range 60 → 11, update
  128 → 15, one-INSERT load 112 → 32 a row; column batch load 88 → 20 a row.
- **Gate** (`build/benchdata/gate8/`, Part 7 vs Part 8 interleaved, two rounds): median 1.05 over
  74 (1.04 over the 58 with steady rounds). Below 1: column update by key 0.63 (noise: that
  workload's rounds ranged 17k–86k), and 2–7% dips on scans that a direct A/B showed level or
  better (`build/benchdata/ab8/p8c-scan.txt`: row scan +4%). Instructions (both compilers in
  `tests/bench/instructions.json`, now Part 8's): GCC 14 lookups −24% to −36%, updates −41% to
  −51%, loads −14% to −43%, scans within ±1%.
- **I/O**: a commit is one `fdatasync` and three writes (frames are one `pwrite` each), 2.2×
  SQLite's commit rate already; bulk loads spend 3–10% in the kernel. No Linux-specific path
  (decisions). `tools/perf/count_syscalls.c` gave the counts.
- Tests: dev 1,018 (with `PlanCacheTest`'s three for runs that reuse vectors, mutation checked), release
  1,015, asan / asan-clang / tsan 1,003, omit 924 (before those three).
- **Left** (decisions): `StatementResult` (rows as vectors of Values, names and types copied per
  run) is 4–5 of a lookup's remaining allocations; ChangeApplier's per-statement maps are most of
  an update's; filters build a selection vector per batch.

**Follow-up: the small wins** (the user's rule, 2026-12-29: 1–2% counts). **Done** (second
commit on `v3/part_8`, 2026-12-29). What was taken, with GCC 14 instructions against `c28e9850`
(`build/benchdata/p8b-gcc14.json`; `tests/bench/instructions.json` now holds these counts):
WAL frames written together, earlier frames before the commit frame on their own (so the
pager test's retry semantics hold; `WalTest`, three `PagerTest`s); checkpoint runs of pages in
one write without recomputing checksums; filters narrow a kept `Selection` in place (index
lookups −3.3%, ranges −1.9%, windows −1.3%/−2.3%); no empty-key group for aggregates without
GROUP BY; `IsLive` keeps its row-group info; UPDATEs that assign no key column on tables whose
only constraints are PRIMARY KEY/UNIQUE skip the full constraint check (updates −10.9%/−9.6%).
Tried and dropped: recycling `StatementResult` (allocations 5 → 0 but −0.03%, and updates,
loads and prepares +1.5–2%). Wall clock (`build/benchdata/gate8b/`, p7 / first p8 / final p8
interleaved, two rounds): final against first, medians 1.039 main, 1.013 wide, 1.011 time
series; bulk load kernel time −35% (`build/benchdata/walab/`). "insert, one commit for all"
(row) looked −8% in `build/benchdata/ab8b/` (8 rounds at 100k) but a 200-transaction timing
alone was level: the suite's checkpoints, not the commit path. Tests: dev 1,028, asan and
asan-clang 1,016 (before the last tests), tsan 1,016, omit 937, release 1,028; mutation
checked. The original list, for reference:

1. **WAL frames written together** (`git stash show -p stash@{0}`; `git stash pop` to resume):
   `Wal::Append` keeps up to `kMaxWaitingFrames` (64) frames in `waiting_` and writes them in one
   `WriteAt` at a commit frame, when full, or in `Sync()`; `Read` serves waiting frames from
   memory; `Rewind`/`Restart`/`Recover` drop them; a failed write drops only the frame being
   appended. Measured worth: 7,500 frames take 10–15 ms one `pwrite` each and 4.6 ms in 64s
   (`scratchpad coalesce.c`; ~1–1.5% of a bulk load; ~0.5% of a commit-each insert). **One test
   fails**: `PagerTest.ACommitThatFailsBeforeItsLastFrameCanBeTriedAgain`
   (`tests/unit/storage/pager_test.cpp` ~line 394: after a reopen, "it refers to page 2, but has 1
   pages"). Likely cause: the test's fault injection fails a frame *before* the commit frame; with
   batching, that frame's write is deferred, so the failure now lands on the commit frame's write,
   which stops the store (`PageStore::WriteFrame` treats a failed commit-frame append as "unknown
   whether it reached the disk"), or the retry no longer rewrites the earlier frames. Read the test
   first; options: write the waiting frames *before* adding a commit frame (so an earlier frame's
   failure is reported as a non-commit failure, as before), keeping the commit frame's own write
   separate only when frames are waiting. Then run `crash_recovery_test`, the fault-injection
   tests, ASan, and `PagerTest.*`.
2. **The checkpoint's copy** into the database file: sort the pages and write runs of consecutive
   page numbers in one `WriteAt` (another ~1% of loads).
3. **The filter's selection vector** (`Where`/`SelectTrue` in `expression_executor.cpp` ~line
   93): a new `std::vector` per filtered batch; reuse one per evaluator (2 allocations per range).
4. **The no-GROUP-BY aggregate's `group_of_.emplace(std::string(), 0)`** per run
   (`executor.cpp` `Consume`, ~line 1757): 1 allocation per `count(*)`/`sum` run; check what reads
   `group_of_` for the no-key group before removing it.
5. **`StatementResult`** (rows as `vector<vector<Value>>`, `columns`/`types` copied per run,
   `ExecuteOn`'s results vector): 4–5 of a lookup's ~5 allocations (~5% of it). Only if the C API,
   protocol and bindings can stay unchanged (e.g. a kept results object in the parse-cache entry).
6. **`ChangeApplier`'s per-statement maps** (`engine/changes.cpp`): most of an update's 15.
7. `alloc_sites.py` lists anything else; `tools/perf/instructions.py --allocations` gives the
   totals (Part 8's numbers are in the commit and ROADMAP).

### v3.8 Part 9: rivals and a real schema (done, pushed on `v3/part_9`)

**Commits** (on `v3/part_9`, from `v3/part_8`): `1a8a2e00` dashboard Part 8; `965e3a9d` text
DECIMALs bound as DECIMAL(18, scale) (a batch of mixed-digit decimals was planned row by row:
lineitem's load 98k → 196k rows/s); `f4697a89` Python and Node bindings' per-call costs;
`32d577e8` the real-data benchmark; `6dedfff0` OR factoring (`FactorDisjunctions`,
`planner/optimizer.cpp`); `87bb34bc` dashboard real data; `5ae59fd3` roadmap; then this handoff.

**The benchmark** (`tools/perf/realdata/`, README in the scripts' docstrings): `superuser.py` and
`tpch.py` make TSVs in PostgreSQL's COPY format; `mapsql_realbench` (`tests/bench/real_bench.cpp`,
`bench` preset) loads a dataset or runs one query in one engine; `run.py load|query
superuser|tpch WORK [--engines ...] [--threads 1,16] [--only Q1,Q2] [--repeat N] [--timeout S]`
samples parameters, runs each query in its own process with a timeout and checks every answer
against SQLite's (numbers to 1e-6); `bindings/run.py WORK` runs each binding against its
language's SQLite. Results of this session: `build/benchdata/realdata/` (and
`/mnt/test_bench/mapsql-v3/results/`). For TPC-H SF10 use `--repeat 2 --timeout 300`.

**Results** (every answer that finished matches SQLite's):

- *Loads*: TPC-H SF10 SQLite 205 s, DuckDB 254, PostgreSQL 181, MapSQL row 565, column 1,198
  (16 GB and 18 GB: MapSQL's files are the largest); Super User SQLite 40 s, DuckDB 50,
  PostgreSQL 74, MapSQL 184 / 249. MapSQL's batch path is still ~2× SQLite's per row (what's
  left: the VALUES operator's `Vector::Resize` per batch, `Session::ExecuteBatch`, a text copy
  per DATE in `bind_typed`).
- *TPC-H SF10*: see v3.8b's table. 11 of 22 queries don't finish in MapSQL; the rest run 5–200×
  behind DuckDB at one core but mostly ahead of SQLite (Q3, Q5, Q6, Q10, Q12–Q15) and close to
  single-core PostgreSQL. SQLite itself timed out on Q7, Q8, Q17, Q20, Q22 and PostgreSQL on Q9,
  Q17, Q20 (5 minutes).
- *Super User* (per pass; lookups 2,000 or 1,000 runs): lookups level with SQLite, 4–5×
  PostgreSQL, 150–800× DuckDB; column-layout aggregates 3–22× SQLite, 2–10× behind DuckDB;
  slower than SQLite: top users by reputation (ORDER BY ... LIMIT 20 without a top-N, 4.5×),
  the self-join "self-answered accepted questions" (3.3×), "top answerers" (1.7×); autocommit
  updates MapSQL 2.05 s, SQLite 2.71, PostgreSQL 1.17.
- *Bindings* (full Super User files): MapSQL beats each language's SQLite on lookups, a post's
  comments, a user's top posts and the aggregate (4–4.6×) in Python, Go, Rust and C++; Node's
  lookups are 7% behind better-sqlite3; updates in one transaction are level, 5–10% behind in
  Node and Go.
- *Synthetic suites, Part 8 against the rivals' baseline*: no rival beats MapSQL everywhere
  (DuckDB wins analytics and loses OLTP 30–300×; PostgreSQL at 16 cores wins TPC-H and loses
  most synthetic workloads; SQLite loses most of both). The only ≥10× loss there: an unindexed
  filter scan against DuckDB (12×).
- *Gate* (`build/benchdata/gate9/`, Part 6 vs Part 9 interleaved, two rounds): median 1.143 over
  74, 56 ≥5% faster, 2 ≥5% slower; the 0.56 on column "insert, one commit for all" was the
  bimodal noise: 8 rounds at 100k (`build/benchdata/ab9/`) give 1.47 (column) and 1.42 (row).
  GCC 14 instructions (`ci14/run.sh check v3/part_9`): within ±0.2% of Part 8.
- Tests: dev 1,028, asan / asan-clang 1,016, tsan 1,016, omit 937, release 1,028; bindings and
  examples 24; all passing. Mutation checked.

**On the test bench** (`/mnt/test_bench/mapsql-v3/`, kept for Part 9.5): `superuser.com.7z`
(complete), `superuser/*.tsv` (4.5 GB), the Super User databases (`superuser-*.{sqlite,mapsql,
duckdb}` and the `superuser` database in `postgres/`, the benchmark's cluster on port 54331,
socket `/tmp/mapsql-realbench-pg-1000`, started and stopped by `run.py`), `params/` (the sampled
values), `small/` (SF 0.01 TPC-H and a 20,000-row Super User sample with every engine loaded:
the quick check while developing), `results/`, `venv/` (py7zr). TPC-H SF10 was deleted after
its run: `python3 tools/perf/realdata/tpch.py /mnt/test_bench/mapsql-v3 10` (21 s), then
`run.py load tpch /mnt/test_bench/mapsql-v3` (~40 minutes for every engine).

ROADMAP item 9: DuckDB and PostgreSQL in every suite (the bench has them already, with the
`bench` preset), a Stack Exchange dump and TPC-H, every binding against its language's usual
store. Agreed with the user on 2026-12-28:

- **Super User's April 2024 dump** (archive.org's last public one, files dated 2024-04-07):
  `https://archive.org/download/stackexchange/superuser.com.7z`, 1.29 GB; posts, users, comments,
  votes, badges, tags, post history and links, millions of rows; with all four engines loaded
  and the XML, ~20–30 GB in `/mnt/test_bench/mapsql-v3/`. (Math, 3.6 GB, would fit if more
  were wanted; Stack Overflow, 72 GB compressed, doesn't.) **`7z` isn't installed**: ask the user
  to `sudo pacman -S 7zip`, or `pip install py7zr`.
- **TPC-H at scale factor 10**, generated locally (DuckDB's `tpch` extension `CALL dbgen(sf=10)`
  then export, or `tpch-dbgen`), also on the test bench.
- A suite of real queries on each (the dump's common ones: a user's posts, a question with its
  answers and comments, tag statistics, top users by reputation; TPC-H's 22), MapSQL against
  SQLite, DuckDB and PostgreSQL at 1 and 16 cores, with results checked to agree.
- The user's goal 8 ("show MapSQL beats every major language on it") became, in the accepted
  plan, each binding (Python, Node, Go, Rust, C++) against that language's usual embedded store
  (sqlite3 / better-sqlite3 / mattn's go-sqlite3 / rusqlite, ...) on the same queries.

### v3.8b Part 9.5: the planner (added by the user on 2026-12-29; done in session A, v3.8e)

Part 9's real data showed that on analytical SQL MapSQL's gap is its **planner**, not its storage
or execution: where the plan is sound (TPC-H Q6, Q14, Q15) MapSQL is within 5–8× of DuckDB at
one core and beats SQLite and single-core PostgreSQL; where it isn't, it times out. The user
asked (2026-12-29) for this to be its own part, **Part 9.5**, between Part 9 and Part 10, on a
branch `v3/part_9_5` from `v3/part_9`, so that v3.0 ships with it. Gate and push as for the other
parts (benchmarks must improve; push for CI after it, with or before Part 10 as the user says).

What Part 9 measured (TPC-H SF10, `/mnt/test_bench/mapsql-v3/results-tpch.json`; best MapSQL
layout at 1 core against DuckDB 1 core, which is 5–8× faster again at 16 cores):

| Query | MapSQL | Why | Fix |
|---|---|---|---|
| Q1, Q11 | error | `sum`/products of DECIMALs overflow 18 digits (`sum(...) is out of range for DECIMAL(18, 6)`; Q11 `810291376524.68 * 0.0001` overflows) | 128-bit DECIMAL arithmetic for aggregates and products (DECIMAL(38, s) results; `common/uint128.h` exists); storage can stay 64-bit |
| Q2, Q4, Q17, Q20, Q21, Q22 | timeout (300 s; SQLite 0.2–34 s) | correlated subqueries (EXISTS, NOT EXISTS, IN, scalar `min`/`avg`/`sum`) run again for every outer row (`BoundSubquery::IsCorrelated`, `expression_executor.cpp` ~line 1288): quadratic | decorrelation: EXISTS/IN → semi join, NOT EXISTS/NOT IN → anti join (NULL-aware for NOT IN), correlated scalar aggregates → a grouped aggregate joined on the correlation keys |
| Q8, Q9 | timeout | 6–8-table joins in written order, no join ordering | join ordering from table sizes (row counts are known: `TableStore`), at least greedy smallest-first with equality edges; build hash tables on the smaller side |
| Q7 199×, Q19 74× (after Part 9's OR factoring), Q5 53×, Q3 33×, Q10/Q12 16×, Q13 10× | slow | join order and build side, no parallel joins, row-at-a-time join probing | the same join ordering; parallel hash join and aggregation over row groups (Part 6's parallel scans only run under aggregates of narrow column tables) |
| Q6, Q14, Q15, Q16, Q18 | 5–9× DuckDB | sound plans | (execution speed: later) |

Already done in Part 9: OR factoring (`(a AND b) OR (a AND c)` → `a AND (b OR c)`, so Q19's key
joins by hash: 13 s → 0.012 s at SF 0.01; `FactorDisjunctions` in `planner/optimizer.cpp`).

Where MapSQL already wins (keep it so: re-run the suites after each change): lookups 1× SQLite,
4–14× PostgreSQL, 96–315× DuckDB; updates 2.3× SQLite, 35–43× DuckDB; aggregates 10–75× SQLite.
No rival beats MapSQL everywhere: DuckDB wins analytics and loses OLTP by 30–300×; PostgreSQL at
16 cores wins TPC-H and loses most synthetic workloads; SQLite loses most of both.

How to measure: `tools/perf/realdata/run.py query tpch WORK --repeat 2 --timeout 300` (the
TPC-H databases must be loaded again if Part 9 deleted them: `run.py load tpch WORK`, about 40
minutes for all engines; `tpch.py WORK 10` regenerates the data in 21 s). Use SF 0.01–1 while
developing (`small/`), SF10 for the gate. Every answer must still match SQLite's. Add golden
EXPLAIN tests for each rewrite and SQL logic tests with NULLs (NOT IN with a NULL is the classic
trap).

### v3.8c Part 9.6: social workloads, to win them (added by the user on 2026-12-29; begun in session A, v3.8e)

Goal 1 of v3.0 for v3.0 itself: MapSQL faster than SQLite and PostgreSQL (1 and 16 cores; DuckDB
too, though it isn't built for this) and than each language's SQLite library, on the queries a
social application runs. Branch `v3/part_9_6` from `v3/part_9_5`.

1. **The suite first** (`tools/perf/realdata/social.py`, or a `social` dataset in `run.py`):
   Super User's users and posts plus a generated **follow graph** (power-law degrees, seeded:
   most users follow tens, a few are followed by hundreds of thousands), **likes** (a table of
   user, post, time) and **notifications**. Queries, each with sampled parameters as `run.py`
   does: a user's profile; a user's **home feed** (latest 50 posts by the people they follow:
   `posts JOIN follows ... ORDER BY creationdate DESC LIMIT 50`); a user's own timeline; a post
   with its comment thread; a post's like count and whether the viewer liked it; **trending
   tags** in the last day/week (a time-window aggregate); unread notifications; and the writes:
   a new post, a like (insert + counter update in one transaction), a follow, marking
   notifications read, at 1 writer and at many through the server (`mapsqld` against
   PostgreSQL's connections; group commit is Part 13's). Every answer checked against SQLite's.
2. **What it will likely need** (measure first; Part 9 already shows top-N and joins losing):
   - **top-N**: `ORDER BY ... LIMIT n` with a bounded heap instead of a full sort (Super User's
     "top users by reputation" is 4.5× behind SQLite);
   - **scans in index order**: an ORDER BY that an index already gives reads it in order and
     stops at the LIMIT (timelines, latest comments);
   - **index nested-loop joins** with the LIMIT pushed into them (a feed is, per followed user,
     their latest posts by index; merge them), and choosing them over hash joins when the outer
     side is small (Part 9.5's join ordering gives the sizes);
   - counters: an UPDATE of one column by key is already fast (Part 8); check it under
     contention; concurrent writers through the server;
   - the Linux commit path (v3.0, "Linux first"): `fallocate`d WAL, `pwritev2(RWF_DSYNC)`,
     measured against the portable path with `tools/perf/count_syscalls.c` and many rounds;
   - bulk loads (2–4.6× behind SQLite on Super User): the batch path's remaining costs (v3.8).
3. **Gate**: the social suite against every rival, the synthetic suites, TPC-H and Super User
   (nothing slower), instructions under GCC 14. Add it to the dashboard.

### v3.8e Session A (2026-12-30): Part 9.5 done, Part 9.6 begun

**Commits** (local, not pushed): on `v3/part_9_5` (from `v3/part_9` at `85f03842`): `f2e58603`
Part 9.5; `5fe040e0` Part 9.6 begun (index joins, the social suite, the change log, the
session plan); then the gate's commit. `v3/part_9_6` starts at that tip. Tests: dev 1,051 pass;
TSan clean on the parallel, join, decorrelation and top-N tests; ASan, release, omit and
`tools/verify.sh` **not yet run** on these commits (do them in B before the push).

**What Part 9.5 built** (decisions in `docs/decisions.md`, "Made in v3", rows 9.5):

- Decorrelation (`planner/optimizer.cpp`, "Decorrelation"): `[NOT] EXISTS` conjuncts of a WHERE
  become semi/anti joins; correlated scalar aggregates with `inner = outer` correlation become
  a LEFT JOIN with the aggregate grouped by the inner keys (`count` and filters under
  DELETE/UPDATE/DISTINCT keep the subquery). Tests: `tests/sql/decorrelation.test`.
- Join ordering ("Join ordering"): estimates from row counts, filter shares, unique keys
  (an equality on a column an index leads: 50 rows; many-to-many joins assumed to multiply);
  greedy from each input, cheapest kept; written order when as cheap or under 1,000 rows;
  smaller side hashed (LEFT -> RIGHT, semi/anti `HASHING LEFT`); OR branches' per-table
  conditions derived (`DeriveTableConditions`). Index joins (`ChooseIndexJoins`, `USING INDEX`
  in EXPLAIN) are 9.6's but live here too.
- `JoinOperator` (`execution/executor.cpp`) rewritten: chained hash table, batch probing,
  semi/anti, either side built, lookup mode for index joins, worker copies (`table_`), key
  filters (`KeyFilter`, `AddKeyFilter` through Filter/Project/Aggregate/Join/Scan).
- Parallel pipelines: `ParallelLeaf`, `RunInChunks`, `WorkerPipeline`, `GroupSource`; the
  aggregate's parallel run and parallel build-side drains use them; build-row marks are atomic
  and the "tail" (unmatched/matched build rows) comes out as the last chunk. Column layout only
  (`ThreadsWorthIt`), as Part 6 decided.
- Top-N (`SortOperator::SetTopN`, set by a LIMIT above it through projections):
  `tests/sql/top_n.test`.
- Wide DECIMAL (`common/int128.h/.cpp`, tests `int128_test.cpp`): sums are DECIMAL(38, s);
  physical kString with an order-preserving 16-byte encoding; casts, arithmetic, comparisons,
  the C API, protocol (16 bytes, checked) and functions (wide args cast to 18 digits);
  columns refuse more than 18 digits.
- Benchmark tooling: `run.py` reads `MAPSQL_REALBENCH` (the driver; session A used
  `build/bench2`, configured with `cmake --preset bench -B build/bench2`), falls back to
  DuckDB's answer where SQLite times out, keeps reference rows in `WORK/reference-*.json`,
  runs multi-statement files as one transaction per parameter line, runs writes once and then
  their undo SQL.

**Results**: TPC-H scale 1 (`/mnt/test_bench/mapsql-v3/sf1/`, `query3.log`, results file
`results-tpch.json`, Part 9's in `results-tpch-p9.json`): all 22 finish, all answers match,
each within 2× of the best of SQLite and PostgreSQL at the same core count (worst: Q2 at one
core, 1.8× SQLite, after key filters). Scale 10 gate: see "Gate at scale 10" below.

**Part 9.6 so far**: `tools/perf/realdata/social.py` made `/mnt/test_bench/mapsql-v3/social/`
(1.57M users, 1.2M posts, 1.8M comments, 11.6M follows, 3.5M likes, 1.4M tags, 4.7M
notifications; **not loaded into any engine yet**: `run.py load social WORK`, ~15 min for all
five). The 20,000-user sample is loaded in `small/` (every engine). On the sample (1 core,
seconds for the whole run of each read): MapSQL wins or matches profile, timeline, likes,
thread (0.014 vs SQLite 0.008), who liked, a tag's posts, who to follow (0.017 vs 0.020),
trending, most followed; **behind**: home feed (0.22 vs 0.14), latest followers (0.17 vs
0.12); writes ~1.2 ms per two-statement transaction once the machine was quiet (PostgreSQL ~1.5,
SQLite ~5; to measure again, quietly).

**Left for session B** (in this order):

0. TPC-H Q19 (12× PostgreSQL at 16 cores) and the column layout's Q9 and Q19 at scale 10 (see
   "Gate at scale 10" below): v3.0's goal 2 needs Q19 within 2×. Check with `run.py query tpch
   /mnt/test_bench/mapsql-v3 --engines mapsql,mapsql-column --only Q9,Q19` (the reference rows
   are kept).
1. Run ASan, release and `omit` builds' tests and `tools/verify.sh`; GCC 14 instruction counts
   (`tools/perf/ci14/run.sh check v3/part_9_6`, ~25 min): CI fails at +3% per workload, and
   9.5 changed `SplittableScan`, the join and aggregate code. Fix regressions or update
   `tests/bench/instructions.json` with the user's agreement.
2. Home feed and followers: scans in index order that stop at a LIMIT (the feed: per followee,
   the latest posts by `posts_by_author_id_created` read backwards, merged, stopping at 50;
   followers: `follows_by_followee_id` plus a time column would need an index; else top-N
   earlier), and cheaper lookups (per-row `GetValue`/`CastExactly`, `ReadDeleted` per
   `GetInto` showed in Callgrind).
3. The commit path: `tools/perf/count_syscalls.c` on the social writes; group commit and many
   writers through `mapsqld` against PostgreSQL's connections (a harness: `tests/bench/
   server_bench.cpp` exists from Part 12).
4. Load the full social dataset into every engine and run `run.py query social WORK
   --threads 1,16 --repeat 3`; every read must match; the goal is MapSQL fastest on each.
5. The synthetic gate (`tools/perf/bench_stages.sh`, v3.3) against Part 9, and the Super User
   suite (`run.py query superuser WORK`), nothing slower.
6. Dashboard: add `p9_5`/`p9_6` stages and the social suite (v3.6); append to `changes.json`.
7. Ask the user, then push `v3/part_9_5` and `v3/part_9_6` for CI; delete `v3/part_7` if
   `git rev-list --count v3/part_7 ^v3/part_9_6` is 0 (keep 2–3 v3 branches).

**Known gaps found in session A** (not fixed): a high-cardinality GROUP BY merges its
workers' partial results on one thread (TPC-H Q18's subquery: 0.43 s at 1 and 16 threads);
GROUP BY of several columns builds a string key per row; key filters only for one-column
joins; `typeof(sum(x))` is folded to a constant and drops the aggregate (one row per input
row); parallel joins only for column-layout probe scans; correlated `count` subqueries still
run per row (the social suite's "a post's likes" uses one; it is fast through its index).

**Gate at scale 10** (`/mnt/test_bench/mapsql-v3/query-tpch-p95.log`; rivals' numbers from
Part 9's run in `results-tpch-p9-sf10.json`): **21 of 22 within 2× of the best of SQLite and PostgreSQL at the
same core count, all 22 finishing, every answer matching DuckDB's** (the reference here; SQLite
wasn't rerun). MapSQL's better layout against that best, at 1 core / 16 cores: Q1 0.32/0.33,
Q2 1.69/0.07, Q3 0.20/0.26, Q4 0.22/0.07, Q5 0.33/0.40, Q6 0.35/0.38, Q7 0.33/0.38, Q8
0.35/0.18, Q9 0.48 (PostgreSQL didn't finish), Q10 0.57/0.57, Q11 0.30/0.49, Q12 0.55/0.41,
Q13 0.93/0.21, Q14 0.43/0.51, Q15 0.58/0.73, Q16 1.18/1.67, Q17, Q20 (neither rival finishes;
MapSQL 1.3 s / 0.44 s and 9.7 s / 8.9 s), Q18 0.49/0.38, Q21 0.33/0.25, Q22 0.12/0.32; **Q19
2.89/12.2** (row 14.4 s at 1 and 16 cores, column 65 s; PostgreSQL 4.97 s / 1.19 s). Part 9
failed 11 of these. DuckDB stays 5–20× faster (conceded, v3.0 goal 3). Also wrong: the column
layout's **Q9 (55 s) and Q19 (65 s) are ~100× their scale 1 times** (0.55 s, 0.50 s), where
10× is expected, and slower than the row layout (22 s, 14 s); their scale 10 plans are in
`/mnt/test_bench/mapsql-v3/plans-q9-q19-sf10.txt`. Look at those first in session B (Callgrind
or timing prints on scale 10, v3.10: Callgrind works, `perf` is not permitted here): a join's
build side, the OR residual per pair, or the 4 GiB cache against an 18 GB file. A first gate
run (`query-tpch-p95-lookups8.log`) found index joins chosen for 570k orders (Q3/Q8/Q9/Q10
20× slower), fixed in `f0dfa1df`.

**Disk**: the test bench had 24 GB free after scale 10's text files were deleted. Scale 10's
databases (MapSQL 2 × ~17 GB, DuckDB ~3 GB) can go before the social load if space runs short;
session D loads them again (`tpch.py WORK 10` + `run.py load tpch`).

### v3.8f Session B, first part (2026-12-30): Q19 fixed, CI's counts, stopped at a checkpoint

The user asked session B to stop at the nearest clean point (it ran long: Q19 turned out to be
a storage-locking problem, not a planner one, and needed new tooling). **Commits** on
`v3/part_9_6` (local, not pushed; `v3/part_9_5` is still at `1009b781`): `46282b3b` (pages read
outside the locks, filters in place), `41c6f46d` (cheaper prepares and projections), then this
handoff. Tests: dev 1,057 pass; `tools/verify.sh` passed all four (dev, asan, asan-clang,
release; it ran while `41c6f46d`'s edits were being made, so run it again before the push);
TSan clean on the pool, parallel, join, top-N and decorrelation tests. Omit build not run.

**What was wrong with Q19 and the column layout at scale 10** (found by sampling stacks: see
"Tools" below): with a 19 GB file and a 4 GiB cache every page of a parallel scan missed, and
`BufferPool::Fetch` and `PageStore::ReadPage` both held their mutex across the `pread`, so 16
workers queued behind one disk read (103 of 110 samples in `lll_lock_wait`). The join was fine.

**What changed**:

- `PageStore::ReadPage` reads the database file without its mutex (safe: a checkpoint only
  writes pages committed at or before the oldest live snapshot, and the reader would have found
  those in the log); log frames are still read under it. `MemoryFile` got a `shared_mutex`.
- `BufferPool` while shared: hits under a shared lock, pins atomic, `Unpin` takes no lock (it
  reads `writer` before dropping its pin: TSan found that race); a miss marks its frame
  `loading`, reads without the lock, and others wanting that page wait on `loaded_`. The
  one-thread path is unchanged and inlined (`FetchShared` is separate: under GCC 14 a combined
  `Fetch` stopped inlining and cost lookups +2.5%). Tests: `BufferPoolTest.WhileShared*`.
- Scans filter in place (`DataChunk::KeepRows`, `Vector::KeepRows`: strings swapped, not
  copied); `Gather` reuses the output's vectors; `Vector::Resize` never shrinks `strings_`
  (spare strings keep their memory), so `Vector` has its own copy (only `Size()` rows) and
  `Swap`. Strings over 15 bytes were being allocated and freed per row and batch. Tests:
  `tests/unit/execution/vector_test.cpp`.
- `ProjectOperator` swaps a column that passes through once instead of copying it.
- `Optimize` decorrelates only plans with a subquery (`PlanHasSubquery`), and `IndexSource`
  takes each node's table index instead of calling `Bindings()` (rebuilt recursively per call).

**Results** (scale 10, `run.py`, best of 2, `/mnt/test_bench/mapsql-v3/results-tpch.json`;
session A's file kept as `results-tpch-p95-sf10.json`): column Q19 65 s -> 4.80 s at 1 core
(PostgreSQL 4.97 s) and 1.21 s at 16 (PostgreSQL 1.19 s); column Q9 55 s -> 7.4 s and 1.79 s;
row Q9 21.5 s, row Q19 13.6 s (row scans stay on one thread, see below). Answers all "same".
**So all 22 TPC-H queries are now within 2× at scale 10** (the better layout against the best of
SQLite and PostgreSQL). Not rerun: the other 20 queries after these changes (do it in the gate).

**Instructions under GCC 14** (`tools/perf/ci14/run.sh check`, against `instructions.json`):
every workload within 3% except **`column/group` +4.0%** (+3.5% was already Part 9.5's, the
parallel aggregate; about +0.5% is the pool's shared lock). `row/prepare` was +7.4%, now +2.0%;
filters -3.5%/-4.3%, windows -2.9%/-5.5%. Under GCC 16 against `1009b781`: filters -2.8%/-3.1%,
windows -3%/-5.4%, prepare -4.7%, lookups -0.4%, column/group +0.9%.

**Found, not fixed**:

- **Parallel row-layout scans** now gain 4–8× when the table is in the cache or bigger than it
  on disk (TPC-H scale 10 row layout at 16 threads, warm: Q1 17 -> 2.2 s, Q6 15 -> 2.3 s, Q19 13.8
  -> 3.6 s), but lose 25–35% on the synthetic suites, whose 64 MB cache is smaller than their
  table while the OS has it cached: every miss takes the pool's exclusive lock twice (118 of
  ~140 samples in `rwlock_wrlock`). `ThreadsWorthIt` still keeps row and PAX scans on one
  thread. The fix is a **sharded pool** (per-shard mutex, page table and CLOCK hand, page id
  hashed to a shard), then enable row-format threads and measure both cases again.
- The social sample (`small/results-social.json`, session A's numbers) has MapSQL **behind
  SQLite on most indexed reads**, not only feeds and followers: profile 0.0034 vs 0.0031 s,
  timeline 0.0205 vs 0.0113, thread 0.0140 vs 0.0081, likes 0.0088 vs 0.0064, who liked 0.0152
  vs 0.0092, a tag's posts 0.0093 vs 0.0039, most followed 0.0017 vs 0.0007 (column 0.0009).
  Callgrind of the timeline (2,000 runs) put `ProjectOperator::Next` first, copying every
  column of all the author's posts before the sort; `41c6f46d`'s swap helps, not measured yet.
  Per query MapSQL is ~12 µs against SQLite's ~5.5 µs. The rest: index-order scans that stop at
  the LIMIT (v3.8e item 2), so only ~20 rows are read and sorted.
- The column layout stores text plainly unless a layout map says `dict` (`USING COLUMN` never
  does); TPC-H's low-cardinality columns would gain from an automatic dictionary choice.
- `ColumnPage::ReadColumnInto` (19% of Q19 at scale 1) and `LocateMiniPage`, which checks every
  entry of a variable-size mini-page on each read.

**Tools made in this session** (in the scratchpad, not the repo; worth adding to `tools/perf/`):
`perf` isn't permitted (`perf_event_paranoid` 2) and `ptrace_scope` is 1, so `eu-stack` can't
attach to a sibling process. A preload that calls `prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY)`
fixes it: `gcc -shared -fPIC -o ptracer.so ptracer.c` with
`__attribute__((constructor)) static void allow(void) { prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0); }`,
then `LD_PRELOAD=ptracer.so CMD &` and `eu-stack -p PID` every 1.5 s; count the frames.
A per-operation Callgrind diff (runs of N and 0 iterations of `mapsql_profile`, both binaries,
`callgrind_annotate`, subtract) found the inlining losses; for GCC 14 the same runs in the
`mapsql-ci14` container against folders `run.sh check REF PATCH` already built
(`/tmp/mapsql-ci14/<hash>-patched`).

**Left for session B's continuation** (in this order; v3.8e's items renumbered):

1. `column/group` under GCC 14 (+4.0%): `tools/perf/ci14/run.sh diff v3/part_9 41c6f46d column
   group 3` names the functions (Part 9.5's `RunInChunks`/`WorkerPipeline`/`GroupSource`, the
   shared lock). Get it under 3% or update `tests/bench/instructions.json` with the user's
   agreement. Then the omit build's tests, and `tools/verify.sh` again (~20 min).
2. The social reads: measure `41c6f46d` on the sample first (`run.py query social
   /mnt/test_bench/mapsql-v3/small`, ~5 min), then index-order scans that stop at a LIMIT
   (timeline, followers, a tag's posts, notifications: read `posts_by_author_id_created`
   backwards, buffer ties on the index's last column, stop once 20 rows are out and the next
   key is worse; the feed merges one such scan per followee), and the per-query overhead
   (Callgrind the timeline again: `TableStore::ReadDeleted` per lookup, `DataChunk::Row`,
   `GetValue`). Goal: ahead of SQLite on every read.
3. The commit path and many writers (v3.8e item 3).
4. The full social load and run against every rival (v3.8e item 4; **~1 h: tell the user
   first**, with the fixes so far, what is left and the expected time — the user's rule for
   session B, 2026-12-30: no run of an hour or more without that notice).
5. The synthetic gate (`bench_stages.sh`, ~45 min) and Super User (~30 min), nothing slower;
   TPC-H scale 10 for MapSQL alone (~15 min) to confirm the other 20 queries.
6. Dashboard and `changes.json` (v3.8e item 6; add this section's two fixes).
7. Ask the user, then push `v3/part_9_5` and `v3/part_9_6` (v3.8e item 7). `v3/part_9_5` is at
   `1009b781`; fast-forward it to `v3/part_9_6` first only if the user wants one branch.
8. Optional, if time: the sharded pool, then parallel row scans.

### v3.8g Session B, continued (2026-12-31): social reads, many writers, CI's counts

**Commits** on `v3/part_9_6` (local, not pushed; `v3/part_9_5` still at `1009b781`), after
v3.8f's `11f06480`: `57f6a7f2` (column text reads, the string hash inlined), `3de8a02e` (index
order under a top-N, capped index joins), `b4865187` (cheaper lookups, top-N cuts, LIMIT),
`728f4025` (correlated subqueries keep their operators), `a7c51dc1` (correlated subqueries
look up through indexes), `b97810aa` (other connections' commits refresh tables; dirty-frame
list), `3b689128` (ordered scans fetch lazily, backwards through `BTree::VisitRangeBackward`;
index joins hand on each probe batch under a top-N), `42727e93` (handoff), `3bd78631` (index
lookups back to their cost), `39417c64` (the scan's row loop restored), then this handoff.
Tests: dev 1,067 pass; `tools/verify.sh` passed all four at `b97810aa` (dev, asan, asan-clang,
release); the omit build 972 pass.

**What changed** (each commit message has the numbers):

- **CI's GCC 14 counts**: `column/group` was +4.0% because GCC 14 stopped inlining
  `HashKeyBytes` (now `MAPSQL_ALWAYS_INLINE`) and every text value a column page read called
  `LogicalType::FixedSize()` out of line (`VariableFieldAt` now). Against `instructions.json`:
  `column/group` -12.2%, `column/filter` -19.7%, every workload within 3% (`run.sh check`).
- **Index order** (`planner/optimizer.cpp`, "Index order"; `IndexAccess::order`,
  `SortPlan::SortedPrefix`, `JoinPlan::SetLookupOrder`): a top-N whose first keys a B+tree
  orders by, after the columns its access pins, reads the index in order (`IN ORDER`, `IN
  REVERSE ORDER` in EXPLAIN), the LIMIT's rows plus one first, and stops once a row is past
  the last kept on those keys. Through projections, filters and index joins' left sides. An
  inner index join under a top-N, whose right index orders by the sort keys after the
  looked-up columns, takes each left row's first LIMIT matches plus ties (`FIRST n EACH`;
  `BTreeIndex::FindInto`'s `runs` mark ties). Tests: `tests/sql/index_order.test`.
- **Per-lookup costs**: `GetInto` turned a row group's whole deleted bitmap into a
  `vector<bool>` per call (2,048 iterations) once the group had a delete; top-N cuts allocated
  chunks and key vectors per run; LIMIT gathered every batch. The timeline went 61.8k -> 39.2k
  instructions per query inside `mapsql_step` (SQLite's `sqlite3_step`: 39.6k).
- **Correlated subqueries**: their operators are built once and run again (`KeptRun`, held by
  the evaluator node); an outer query's column is now an index lookup value
  (`IsLookupValue`, `EvaluateConstant`), and `ScanPlan::Expressions()` includes the access's
  values so projection pushdown keeps the outer columns they read (a test caught that).
- **Many connections** (`Database::Begin`): another connection's commit used to reload the
  whole catalog (189k instructions per statement through `mapsqld`, every kept plan made
  again). Now a header **schema counter** (offset 128; `TableStore::MarkCatalog`,
  `Pager::NoteCatalogChange`) says when the catalog changed; otherwise `RefreshTables` has each
  table and index read again what changed (`Pager::TakeChangedPages`): row groups when the
  root changed, totals and tails always, hash index state, zone map bounds. Unknown pages
  (after a checkpoint) or a broken store still reload. Tests: `tests/sql/connections.test`
  (every part mutation-checked). Commits also no longer scan the whole pool for dirty pages.
- `run.py`'s undo of the social writes now takes back their counter updates (runs after the
  first saw changed counters: "different rows").

**Results, social sample** (`small/`, 1 core, whole run, MapSQL row vs SQLite; session A in
`small/results-social-sessionA.json`): **ahead** on home feed 0.085 vs 0.132, timeline 0.0095
vs 0.0108, who to follow 0.0147 vs 0.0192, trending, every write (1 writer, ~1.35 ms a commit,
one `fdatasync`); **level** on likes and the viewer's 0.0042 vs 0.0041; **behind** on profile
0.0033 vs 0.0030, thread 0.0114 vs 0.0081, who liked 0.0103 vs 0.0090, latest followers 0.128
vs 0.122, a tag's posts 0.0053 vs 0.0037, most followed (row layout) 0.0014 vs 0.0007 (column
0.0006). Sample authors have a post or two each, so the LIMIT work shows more on the full set.

**Results, full social set** (`/mnt/test_bench/mapsql-v3/social*`, loaded into all five
engines; `results-social.json`, best of 3, at `b97810aa`, the morning of 2026-12-31 with the
user's browser open; every answer the same as SQLite's): MapSQL's better layout is **fastest of
all five** on the home feed (0.23 s; SQLite 2.25, PostgreSQL 1.51, DuckDB 27), timeline,
unread notifications, who to follow, trending this week, a new post, a follow, a comment (1
core); **behind** on profile 1.2x SQLite, thread 1.3x, likes and the viewer's 1.25x, who liked
1.09x, latest followers 1.03x, trending this month 1.09x (1 core), most followed (row 5x SQLite;
column 0.038 s against DuckDB's 0.008), mark notifications read 1.3x PostgreSQL, and at 16
cores PostgreSQL edges the writes (1.1-1.2x). **A tag's latest posts was 6.8x behind SQLite**
(0.133 s): fixed in `3b689128`, now 0.0175 s against SQLite's 0.0194 (measured alone, not yet
in a full run). Loads: MapSQL 124 s (row) and 134 s (column) against PostgreSQL 38, SQLite 43,
DuckDB 53: `notifications` alone 39 s against 4-5 s, and indexes 37 s against 14-17.

**The synthetic gate** (`tools/perf/bench_stages.sh /mnt/test_bench/mapsql-v3/gate-p96 2`,
Part 9's `mapsql_bench` against `b97810aa`'s, binaries kept in `mapsql-v3/bin-b/`): 74
workloads; faster by >10%: column time window +59%, fetch a whole order +31%, update an order's
status +13%, PAX update by key +10%; slower by >10%: PAX and column "insert, one commit for all"
(-55%, -13%: the bimodal checkpoint workload of v3.3), column "aggregate by group" -24% (rounds
>30% apart), **PAX "insert, a commit each" -12%** (rounds agree). Two rounds, a busy machine:
**run it again with 4 rounds on a quiet machine before the push**.

**Super User** (MapSQL against `results-superuser-before-b2.json`, Part 9's): much faster on
the heavy queries (top answerers -75% row / -86% column, top users by reputation -67% / -89%,
self-answered -67% / -89%, bump a user's views -41%); three column-layout lookups +11-14% on
4-15 ms (noise, the row layout faster on each). Every answer the same.

**TPC-H scale 10** (MapSQL only, `results-tpch.json`; before: `results-tpch-before-b2.json`):
every answer the same; the column layout faster on most (Q3 at 16 cores 0.51 -> 0.31 s, Q17
0.44 -> 0.20, Q21 1.21 -> 0.89), **but column Q9 and Q19 at 16 cores 1.79 -> 5.68 s and 1.21 ->
6.71 s, and the row layout 25-35% slower almost everywhere**. Session B's first part's own
build (`11f06480`, `bin-b/mapsql_realbench-b1`) gives the same numbers now
(`mapsql-v3/tpch-ab.log`): the machine, not the code. The browser and other apps held ~10 GB
and the 12 GB social load had churned the page cache, so the 16-18 GB scale 10 files no longer
stay cached and Q9/Q19's 16 threads wait on the disk again. **Session D: run TPC-H scale 10 on
an idle machine** (browsers closed, `free -g` showing ~25 GB available), or give MapSQL's run
a bigger cache.

**Many writers** (`mapsql_server_bench`, a commit per row, test bench NVMe; PostgreSQL 18 with
`pgbench -c N -j N` and the same one-row INSERT, `small/postgres`): MapSQL 1.2k / 2.2k / 6.3k
commits/s at 1 / 4 / 16 clients (was 1.2k / 1.7k / 4.4k), PostgreSQL 1.48k / 3.75k / 13.2k,
SQLite 0.67k / 0.64k / 0.44k. **Still behind PostgreSQL** from 4 clients on.

**Found, not fixed**:

- **The server's rounds**: `mapsqld` runs every connection's request in turn on one thread,
  then syncs once, then answers; executing (~95 us a commit) and syncing (~1 ms) never
  overlap, where PostgreSQL's backends execute while a sync is in flight. A sync thread (sync
  everything committed so far, release the answers it covers, keep executing meanwhile) would
  give max(execute, sync) per round, and cheaper statements the rest. Also at one client
  MapSQL's server is 1.2k vs PostgreSQL's 1.48k.
- **Per-query cost and code size**: on the timeline MapSQL and SQLite run about the same
  instructions per query (52k vs 51k with the driver), but MapSQL takes ~430 more
  instruction-cache misses (Cachegrind's simulation) and ~120 more data misses: its path
  through session, interpreter, plan run, operators and C API is much bigger. Every result
  row is also turned into `Value`s (`DataChunk::Row`, `StatementResult::rows`) for the C API;
  reading columns from the batch would save ~7k instructions per timeline query and most
  allocations. B+tree searches are ~50 key compares per lookup (`CompareKeys`, ~70
  instructions each; memcmp was slower, per its comment).
- Profiling notes: never run two processes on one MapSQL file at once (the second fails to
  open it: parallel measurements were wrong); `--toggle-collect=mapsql_step` with runs of 1
  and 2 passes gives warm per-query counts.
- Loads: MapSQL loads `notifications` 8x slower than SQLite (39 s vs 4.7 s at full size),
  `follows` 2.6x, indexes 2.2x. `notifications` has a NULL-able `post_id` and a text `kind`:
  look at the batch path's NULL and string handling first.
- Most followed users (`ORDER BY followers DESC, id LIMIT 20` over 1.57M users, no index):
  the row layout's full scan and top-N is 2x SQLite's; the top-N compares every row with
  `Before()` over all keys (a first-key fast path would help).

**The quiet-machine run** (the user away, 26 GB available; `mapsql-v3/session-b-quiet.sh`,
log `session-b-quiet.log`, `3b689128`'s binaries in `bin-b/*-3b68`):

- **Synthetic gate, 4 rounds** (`mapsql-v3/gate-quiet/`, Part 9 against `3b689128`): 74
  workloads, 12 faster by >5% on both the best and the median round (column time window +55%,
  hybrid fetch a whole order +28%, column filtered aggregate +17%, inserts with a commit each
  +8% best / +24-29% median: the morning's -12% was noise), **3 slower: "lookup, with an
  index" -7% in all three layouts** (rounds within 1-4%). `b97810aa` had been ~2% below Part 9
  there, `3b689128` 7%: `BTreeIndex::FindInto`'s range, split out for `FindSome`, cost ~300
  instructions a lookup. Fixed in `3bd78631` (the key built in place, one string copy fewer
  than before; the scan's lazy checks off the lookup path; and `ScanPlan::Expressions()` hands
  on an access's values only when they read an outer row, `IndexAccess::reads_outer`, which
  `a7c51dc1` had done for every scan): GCC 16 `row/index` 11,207 -> 11,006 (`b97810aa`
  10,900), `row/pk` 12,510 -> 12,311, `row/prepare` 61,794 -> 60,577 (`b97810aa` 60,782).
- **CI's GCC 14 counts at `3b689128`** failed `row/index` +3.7% and `row/prepare` +3.2%
  (limit 3%); everything else within it, `column/group` -12.1%, `column/filter` -19.8%.
- **Social, full size** (`results-social.json`; the morning's in `results-social-b97810aa.json`):
  every answer the same; MapSQL's better layout **fastest of all five** on profile, feed (0.21
  s; PostgreSQL 1.35, SQLite 2.25), timeline, unread notifications, who to follow, trending
  week and month, a tag's latest posts (0.0174 vs SQLite 0.0173 at 1 core, ahead at 16), a
  follow (1 core); **behind**: thread 1.3x SQLite, likes and the viewer's 1.11-1.14x, who liked
  1.06-1.10x, latest followers 1.02x, most followed 5x DuckDB (column 0.037 s; SQLite 0.055),
  the writes against PostgreSQL 1.0-1.4x and mark notifications read 1.5-1.95x. PostgreSQL
  logs records; MapSQL logs whole pages (~35 KB a commit for a follow): the commit path's
  next step (page deltas or record logging) is session C's.

**Left for session B** (in this order):

1. Done: CI's GCC 14 check and `tools/verify.sh` passed on `3bd78631` (`row/prepare` +2.5%,
   `row/index` +2.3%; all four verify builds). `39417c64` then won back 2.6% of wall clock on
   index lookups at equal instructions (the scan's row loop restored, the lazy state behind a
   pointer: `mapsql_profile row/index` 954k -> 998k ops/s, `b97810aa` 979k); CI's GCC 14 check
   passed on it too (all 18 within 3%: `row/index` +2.2%, `row/prepare` +2.4%) and
   `tools/verify.sh` passed all four builds (dev and release 1,067, asan and asan-clang 1,055). Gate at `39417c64`
   against Part 9, 2 rounds (`mapsql-v3/gate-loop/`): 18 workloads faster by >5%, 4 slower, all
   known-noisy (inserts, update by key, delete a tenth); **`mapsql_bench`'s "lookup, with an
   index" still ~5% behind Part 9** in row and column (2% of it predates this session:
   `b97810aa`): left for session C (instruction counts are only +2%; look at the cache misses).
2. Done (2026-12-31, with the user's yes): `v3/part_9_5` (`1009b781`) and `v3/part_9_6`
   pushed for CI; `v3/part_7` and `v3/part_8` deleted (both contained in `v3/part_9_6`).
   GitHub's v3 branches: `v3/part_9`, `v3/part_9_5`, `v3/part_9_6`. CI: `v3/part_9_6` passed
   (run 52917769542); `v3/part_9_5` failed only "Instruction counts (Cachegrind)" (`row/prepare`
   +7.5%, `column/group` +3.4% at `1009b781`), the regressions `41c6f46d` and `57f6a7f2` fixed
   on `v3/part_9_6`. Left as it is unless the user wants it fast-forwarded or deleted.
3. The dashboard moves to session D (its plan already has the final results): Part 9's,
   9.5's and 9.6's stages (v3.6's steps), the social suite, `changes.json`.

**Carried to session C** (social goals v3.0 still misses; before Part 10's campaigns, unless
the user says otherwise): the server's sync thread (many writers against PostgreSQL), the
commit's bytes (whole pages logged; PostgreSQL leads single-writer commits by up to 1.4x and
mark-as-read by 2x), the per-query cost (results kept as `Value` rows, code size), the four
smaller reads still behind (thread, likes and the viewer's, who liked, followers), most
followed, the loads, and `mapsql_bench`'s "lookup, with an index" (~5% behind Part 9).

### v3.8h Session C (2026-12-31): 9.6's leftovers and Part 10, done and pushed

**Commits** on `v3/part_10` (branched from `v3/part_9_6`; pushed 2026-12-31 with the user's
approval; `v3/part_9` and `v3/part_9_5` deleted, both contained in it), each message with its
numbers: `aead18a9` (the server's sync thread), `9e3b57f7` (changed pages by binary search, the
header kept), `0436fead` (a batch's NULLs share a plan), `68c63ae6` (B+tree indexes built in key
order), `7bc0c4cc` (parallel top-N), `4e63cbfb` (statement time limit and `mapsql_interrupt`),
`40bf5ddb` + `8cdc87f6` (the 2.2.0 fixture), `55435326` (`social.py --copies`, the dataset
`social3`), `9c422b48` (`SO_EXCLUSIVEADDRUSE` on Windows), `70392889` (the evaluator's
constant-fill bug the differential found), `e66784d3` (a time-limit test), then this handoff.
Tests: dev and release 1,083, asan and asan-clang 1,071, all passing. **CI** on `v3/part_10`
(run 52969046584): 11 of 12 jobs pass (Linux, sanitizers, TSan, Windows MSVC, macOS Clang, no
network, instruction counts, Linux and Windows packages); "Packages (macOS)" was cancelled three
times without a machine ("The job was not acquired by Runner of type hosted ... capacity
constraints ... macOS arm64"): GitHub's shortage, not the code. Session D: check the run for
this handoff's push, or `gh run rerun <id> --failed` until it gets a runner.

**What changed**:

- **The server's sync thread** (`server/server.cpp`): `mapsqld` used to run each round as
  execute, sync, answer. Now a sync thread syncs the log on request (`PageStore::SyncLog` syncs
  without the store's lock, the commits it covers having been written as they committed;
  `PageStore::Durable()` says how far), and wakes the loop through `Socket::Pair` (socketpair,
  or a checked loopback pair on Windows). Each answer is tagged with the newest commit when it
  was made and goes out once `Durable()` reaches it; between requests the loop starts a sync if
  commits wait. With one connection it syncs inline (the hand-offs cost 15% there). First version
  re-tagged waiting answers on every round and gained nothing: the tag is set only when output is
  made. 16 clients 6.0k -> 8.8k commits/s on the test bench NVMe (PostgreSQL 13.2k), 4 clients
  2.3k -> 2.9k, 1 client 1.3k.
- **`PageStore::ChangedPages`** walked every remembered commit (up to 1M pages' worth) on every
  transaction's `Begin`: 14% of a statement through `mapsqld` at 16 clients, growing with every
  commit. Binary search now; and `Pager::Begin` reads the header again only when page 0 changed.
  16 clients on tmpfs (syncs free) 20.7k -> 60.2k commits/s.
- **Batches with NULLs** (`Session::ExecuteBatch`): a NULL-able column's untyped NULLs made rows
  "unlike", so the batch ran a statement per row and bound most rows again (notifications loaded
  at 8.2 us a row). A NULL now fits any type, and the plan is bound with each column's first
  value that isn't NULL. Notifications on the sample 0.81 -> 0.20 s (SQLite 0.11).
- **`CREATE INDEX`** reads only the key's columns and inserts a B+tree's entries sorted (slices
  of up to 512 MB), so each is appended to the last leaf: follows' index 0.279 -> 0.179 s on the
  sample (SQLite 0.084).
- **Parallel top-N** (`SortOperator`): ORDER BY ... LIMIT over a splittable scan keeps each
  chunk's first rows on worker threads and merges them in chunk order. Most followed (column)
  37 -> 14 ms at 16 threads (SQLite 53, PostgreSQL 50, DuckDB 7). What is left there: reading
  `name` for 1.57M rows to keep 20 (23 ms of the 37 on one thread): late materialization.
- **Statement time limit and interrupt** (v3.0's security goal): `Database::SetStatementTimeout`
  / `DatabaseOptions::statement_timeout`, `Database::Interrupt`, checked
  (`Database::CheckRunning`, a relaxed atomic load; the clock only when a limit is set) at each
  row group a scan reads, each batch a join makes, each chunk a parallel worker takes, each
  `WHILE` and `FOR` iteration; `kInterrupted` / `MAPSQL_INTERRUPTED` (16); C API
  `mapsql_interrupt`, `mapsql_statement_timeout`, URI `?statement_timeout=MS`; `mapsqld
  --statement-timeout MS` (60 s by default; a server's connection answers both C calls with
  `MAPSQL_NOT_SUPPORTED`). Python maps 16 to `OperationalError`. Decisions in
  `docs/decisions.md` (Part 10 rows). Tests: `tests/unit/engine/statement_limit_test.cpp`,
  `ServerTest`, `capi_test.c`, Python; each check's removal fails one.
- **2.x files**: `tests/data/v2_2_0_layouts.db`, made by the `v2.2.0` tag's shell (every layout,
  old B+tree entries, hash and zone-map indexes, a view, routines, an overflow chain),
  `FormatCompatTest` with 2.2.0's own answers before and after changes, and
  `TableIndex::CheckStructure`.
- **`social3`** (the user's choice: three times, not ten; ten needs 150-190 GB across every
  engine): `social.py --copies 3`, 4.7M users, 3.6M posts, 5.4M comments; follows and likes drawn
  across the copies. TPC-H scale 10 and 1 were deleted for the disk.

**Security review of what v3 changed** (Part 10; section 11's style; severity for a server
reachable from a network):

| # | Change | Finding | Severity | Status |
|---|---|---|---|---|
| 13 | Statements had no end (section 11's open issue) | An endless statement stalled `mapsqld` | High | **Fixed** (`4e63cbfb`): 60 s limit by default, `mapsql_interrupt` embedded. Still: a logged-in user can keep the server busy 60 s per statement (one request at a time); per-connection execution threads would end that |
| 14 | `Socket::Listen` (since v2, found now) | On Windows `SO_REUSEADDR` lets another program bind `mapsqld`'s port and take its connections (and, without a pinned key, collect SCRAM proofs) | Medium | **Fixed** (`9c422b48`): `SO_EXCLUSIVEADDRUSE` |
| 15 | Hash joins and GROUP BY (Part 6, 9.5) | Keys hash with a fixed function: chosen keys can share buckets and make a join or GROUP BY quadratic | Low | **Open**: bounded by the time limit on a server; a per-process random seed is the fix (output order doesn't depend on hashes); v3.1 |
| 16 | `CREATE INDEX` in key order (session C) | Holds up to 512 MB of entries while it sorts | Low | **By design**: one statement at a time on a server; the limit stops a huge build |
| 17 | Group commit's sync thread (session C) | An answer must not leave before the sync covering what it saw; a failed sync must not answer | — | **Reviewed**: tagged answers, `ServerTest.AnAnswerWaitsForTheSyncOfWhatItToldOfWhileOtherRequestsRun` (a held log sync), TSan clean |
| 18 | Pages read without the store's lock (9.6), the log synced without it (session C) | A checkpoint or log restart racing a reader or a sync | — | **Reviewed**: a checkpoint writes only pages at or before the oldest snapshot; a sync's target commits were written before it; crash and model campaigns at scale |
| 19 | Parallel scans, joins, aggregates, top-N (6, 9.5, session C) | Data races between workers sharing the pool | — | **Reviewed**: TSan on the pool, parallel, join, top-N and limit tests; only outside writing transactions |
| 20 | B+tree keyed values, key-length hints (2, 7) | A damaged file | Low | **Tested** as damage (`BTreeTest`), and 2.2.0's files (`FormatCompatTest`). No fuzzer reads database files: files are trusted input today; a page fuzzer would be v3.1's |
| 21 | Wide DECIMALs (9.5), in-place UPDATE (3), WAL batching (8) | Wrong answers or lost commits | — | Campaigns (below) |
| 22 | `mapsql_interrupt` (session C) | Called while the connection closes | Low | **Documented**: like SQLite's, the caller must not close the connection meanwhile |
| 23 | Expression evaluator (since 2.x, found by the differential) | A constant inside AND/OR read NULL on a batch after one that skipped it: wrong answers | — | **Fixed** (`70392889`) |

**Campaigns** (`/mnt/test_bench/mapsql-v3/session-c-runs2.sh`, logs in `mapsql-v3/session-c/`):
the four fuzzers (parser, JSON, statement, server) 60 minutes with 2 workers each, no crash,
leak or timeout (corpora 9.5k, 7.3k, 4.2k, 2.0k inputs, in `mapsql-v3/fuzz/run-*`); the SQLite
differential on 4 seeds x 3M queries found **11 wrong answers, all on PAX tables with 3-row
groups and in 2.2.0 too**: the evaluator's constant-fill bug, fixed in `70392889` with
`ExpressionEvaluatorTest.AConstantSkippedOnASmallerBatchFills...`, after which the same four
seeds ran again clean (12M queries, 0 differences, `session-c/differential-fix-*.log`); the randomized suites (crash,
model, equivalence, batch, parallel, limit, fixture) at scale 100 on 3 seeds pass but for one
new time-limit test that assumed a 64M-row join outlasts 1 s (fixed, `e66784d3`). CI's GCC 14
counts (`tools/perf/ci14/run.sh check HEAD`): all 18 within 3%, column filter -20.8%, column
GROUP BY -13.0%, row/index +2.1%, row/prepare +2.4%. `tools/verify.sh` passes all four builds
(dev and release 1,083 tests, asan and asan-clang 1,071).

**The gate** (quiet machine, binaries in `mapsql-v3/bin-c/`): synthetic suites against Part 9.6
(`39417c64`), best of 3 rounds (`mapsql-v3/gate-c/`): median 1.002 over 74; faster: row "delete
the oldest tenth" 2.0x, row "update by key" 1.48x, hybrid "update an order's status" 1.11x;
slower: "insert, one commit for all" (bimodal, v3.3) and four 16-thread column aggregates
(revenue of shipped orders -22%, revenue by region -8%, filtered aggregate -8%, aggregate by
group -6%), whose GCC 14 counts are no worse. **Re-checked** after the runs (`mapsql-v3/gate-c2/`, 4 rounds,
against the final build): the four aggregates are level (0.98-1.06; revenue of shipped orders
+3%, its rounds tighter than 9.6's), so that was noise; median 1.002 over 74, 9 faster and 3
slower by >5% (PAX update by key, row insert with one commit, hybrid update of an order's
status: the noisy ones of v3.3).

**Social, full size** (`results-social.json`; before: `session-c/results-social-before.json`;
every answer the same as SQLite's): MapSQL's better layout is fastest of all five engines on 21
of 36 query x thread pairs: profile (now ahead of SQLite, 4.9 vs 6.4 ms), feed (0.21 s,
PostgreSQL 1.33), timeline, unread notifications, who to follow, trending week and month, a
follow and a comment at 1 core; behind: thread 1.28x SQLite (1 core), likes and the viewer's
1.12x, who liked 1.08x, latest followers 1.02x, a tag's latest posts 1.02x (all ahead at 16),
most followed 1.73x DuckDB at 16 (was 3.6x), the writes 1.0-1.4x PostgreSQL and mark
notifications read 1.6-1.7x. Loads: row layout 124 -> 74 s (notifications 39 -> 12.8, indexes
37.7 -> 20.7), column 134 -> 86 s; SQLite 43, PostgreSQL 38, DuckDB 53.

**social3** (`results-social3.json`, `load-social3.json`; 4.7M users, 3.6M posts, 5.4M
comments, 34.7M follows, 10.6M likes, 14.2M notifications; every answer the same): fastest on 16
of 36: the feed (0.19 s, PostgreSQL 1.40), timeline, who to follow, trending and every 16-core
read but a tag's posts and most followed. What scales worse than the rivals: **a tag's latest
posts** (level at 1x, 2.38x SQLite at 3x, 1.66x PostgreSQL at 16: look at its plan), **mark
notifications read** 2.5-3.6x PostgreSQL, the other writes 1.2-1.8x (bigger trees, whole pages
logged per commit), the small reads 1.16-1.27x SQLite at 1 core, most followed 1.32x DuckDB at
16. Loads: MapSQL row 257 s, column 287, PostgreSQL 147, SQLite 165, DuckDB 178 (follows as
fast as DuckDB; notifications 37 s vs 15-18 and indexes 77 vs 64 are the gap).

**Super User** (MapSQL only, against session B's): every answer the same, but a median 1.19x
slower and some 1-core lookups 2-2.5x, the 1-core pass first (cold) and 16 cores 1.17x: the page
cache, after `social3` and the reload pushed the 12 GB files out. **Re-run warm** (a warming pass, then best of 3): median 1.003 over 32
pairs against session B, lookups level again (a user by id 5.0 -> 4.4 ms at 1 core), top users
by reputation 0.52x at 16; still slower at 1 core only: a post's votes by type 2.7 -> 5.1 ms and
top tags 0.2 -> 0.4 ms (both level at 16 cores, which run just after: likely the cache again;
confirm in session D's idle-machine run).

**Disk** (the user's choice, 2026-12-31): TPC-H scale 10 and 1, `dev1/` and Super User's TSVs
(remade from `superuser.com.7z` by `superuser.py`) deleted; `social3`'s TSVs deleted after
loading; 14 GB free. Session D reloads TPC-H scale 10 (~35 min) for the final run.

**Carried to session D** (before its final benchmark run): a tag's latest posts at scale (its
plan), the commit path (whole pages logged: mark notifications read 2.5-3.6x PostgreSQL at 3x),
the per-query cost of the small reads, late materialization for most followed (DuckDB 1.3-1.7x
at 16 cores, 5-9x at 1), loads (notifications and index builds), the hash seed (finding 15),
the many-writers gap (8.8k vs PostgreSQL's 13.2k commits/s: per-connection execution would be
the next step), the fuzzers' totals (`-print_final_stats`). The progress page for these runs:
https://claude.ai/artifact/6LPXQztw1sMAVcaALYk3Gs (a Data artifact; its rows are in its store).

### v3.8i Sessions D and E, merged (2026-12-31 to 2027-01-01): final run, docs, the 3.0.0 release

The user (2026-12-31) chose to skip session D's heavy changes (anything that reopens core
decisions such as the WAL or the server's threading), take only quick wins and security fixes,
merge sessions D and E, and roll everything left into one document, `plans/v4.0.md` (v3.1's
AI-era data plan included: "v3.1" is now v4.0).

**Code**: `10b28390` seeds the join and GROUP BY key hashes per process from the OS's random
source (security finding 15; GCC 14 counts all within 3%); `41c85cde` version 3.0.0 and the Go
module path `/v3` (go.mod, tests, examples, the bindings benchmark; soname `libmapsql.so.3`);
`c98ec03e` the version test expects 3. Found and only documented (v4.0): `avg` of a DECIMAL stays
18 digits, so an average of 10^12 or more is out of range; "a tag's latest posts" costs ~4 us per
joined row at 3x scale (1.8 at 1x): the posts_pkey lookup, no quick fix.

**The final run** (`/mnt/test_bench/mapsql-v3/session-d-final.sh`, idle machine, binaries in
`bin-d/` at `10b28390`): synthetic suites with every engine plus a second MapSQL round (against
2.2: 73 of 74 faster by >5%, none slower, median 1.70x); social, social3 (16 of 36 query x core
pairs fastest, as session C), Super User, the bindings (Node lookups 13% behind better-sqlite3);
TPC-H at scale 1 (the disk can't hold scale 10 beside the social data; the user chose scale 1 and
kept session B's scale-10 results). **Lesson**: pass `--timeout 300` to `run.py query tpch`
(the default is 1800 s): SQLite's and PostgreSQL's Q17/Q20/Q22 ran for up to 29 minutes until a
watcher (`tpch-limit2.sh`) killed any driver past 300 s. Then the differential (2 seeds, 6M
queries, 0 differences), the scaled suites (43 passed; the B+tree model tests at scale 100 take
~70 min), `verify.sh` (all four builds pass after the version-test fix).

**Docs**: `docs/results/benchmark-3.0.0.md` (generated tables: `tools/perf/realdata/report.py`
for the real data; raw results in `docs/results/realdata-3.0.0/`), charts on 3.0.0 vs 2.2.0
(`tools/docs/charts.py`, `benchmark-2.2.0.json` from 2.2's baseline), `docs/internals/planner.md`,
wide DECIMALs in types.md, the performance guide, the 3.0 campaign and v3's security review in
`docs/results/testing.md`, release notes, README, home page. Contribution pipeline:
`CONTRIBUTING.md`, `SECURITY.md`, issue forms and a PR template in `.github/`, labels
(bug, performance, feature, needs-triage, confirmed, accepted, needs-repro), private
vulnerability reporting on.

**The release** (the user's yes, 2027-01-01): `releases/v_3_0_0` = `v3/part_10` + the Go
amalgamation commit `4689700a`, tagged `v3.0.0` and `bindings/go/v3.0.0`; environments `npm` and
`crates-io` created and `NPM_TRUSTED_PUBLISHING` / `CRATES_TRUSTED_PUBLISHING` set to true, so the
tag's Release run publishes PyPI, npm and crates.io itself (run 53035376212) and drafts the
GitHub release for the user to publish. `bsql-archive` = v1.0.2's commit (old main + the fix);
`main` force-pushed to `a26c6fb4` (3.0.0 minus HANDOFF.md, RESUME.md, ROADMAP.md,
tests/bench/results-part12.md, tools/perf/dashboard/). Site deployed as 3.0 = latest. Branches
kept (the user's choice): main, gh-pages, bsql-archive, releases/v_2_2_0, releases/v_3_0_0,
v3/part_10; releases/v_1_0_2 and v3/part_9_6 deleted. The test bench folder is deleted after the
release (the user's choice; results are in `docs/results/realdata-3.0.0/`).

### v3.8d v3.1: AI-era data (now v4.0: see plans/v4.0.md, section 2)

Goal 1's second domain, chosen by the user for v3.1. Plan it with the user before building (a
new type and index are decisions for them). The likely pieces, and the rivals to beat at 1 and
16 cores (sqlite-vec for SQLite, DuckDB's `vss` extension, PostgreSQL's `pgvector`, each
language's usual choice):

- a `VECTOR(n)` type (float32; maybe float16/int8), distance functions (L2, cosine, inner
  product) with SIMD kernels (AVX2/AVX-512 on Linux x86, NEON on ARM, a portable fallback);
- exact k-nearest-neighbour search as a top-N over a distance (Part 9.6's top-N), which the
  column layout suits: vectors in a column group of their own, metadata beside them (MapSQL's
  layout maps are a real advantage here);
- an approximate index (HNSW), filtered search (metadata predicates with the vector order), and
  hybrid search with full text (an inverted index and BM25) for RAG;
- agent memory and conversation logs: append-heavy, by session and time (the time-series suite
  plus lookups), which MapSQL already does well;
- a suite of embeddings (a public set such as a few million 384- or 768-dimension vectors, on
  the test bench), queries checked against an exact answer, recall measured for the index.

### v3.9 Part 10: hardening (done in session C, v3.8h)

Branch `v3/part_10` from `v3/part_9_5`. The long differential (against SQLite), crash-recovery
and fuzzing campaigns in release builds (`MAPSQL_TEST_SCALE`, the fuzz preset's
`mapsql_parser_fuzzer`, `mapsql_json_fuzzer`, `mapsql_server_fuzzer`: copy them out of this
checkout first, libFuzzer's `-jobs` can't run a path with a space); a security review of
everything v3 changed (parallel scans, the B+tree keyed-value format, `Status`, in-place
updates, WAL batching, Part 9.5's rewrites; section 11's style, findings in a table); and
compatibility tests: 2.x files (no key-length hints, keyed-value flag clear, catalog v3) open,
read, write and pass `Check()` in 3.0 (make the files with the `v2.2.0` tag's build and commit
small ones as fixtures); **a statement timeout and interrupt** (`mapsql_interrupt`, a
per-statement limit, the server using them: v3.0's security goal); the ease-of-use check
(v3.0). Then the gate, the push of 9.5, 9.6 and 10 for CI (v3.1 step 4), report.

### v3.9b Docs for v3 (after Part 10)

The user asked (2026-12-29) for the docs to be updated before the release. **Never edit
`documentation/`** (the user's LaTeX book). What changed and where it belongs:

- `docs/guide/performance.md`: parallel scans (`threads=N`), the kept plans and buffers, what
  v3 made faster, the real-data results and where MapSQL stands against SQLite, DuckDB and
  PostgreSQL (honestly: the TPC-H gaps that remain after Part 9.5).
- `docs/results/`: a v3 benchmark page beside `benchmark-2.1.0.md` (the synthetic suites from
  `build/benchdata/` and the real-data results, with charts through `tools/docs/charts.py`),
  `benchmarks.md`'s summary, and `testing.md` with Part 10's campaigns.
- `docs/reference/`: `c-api.md` (DECIMAL(18, s) for text decimals, `cache_pages`, `threads`),
  `types.md` (DECIMAL limits, or 38 digits if Part 9.5 widens them), `bindings.md` (nothing
  changed in the APIs; note the speed), `layouts.md` (keyed-value B+tree leaves:
  `docs/internals/storage.md` already has it).
- `docs/internals/`: the optimizer's rewrites (OR factoring, Part 9.5's decorrelation and join
  ordering), parallel scans, the WAL's batched frames (storage.md has it).
- `docs/release-notes.md`: a 3.0.0 entry; `README.md`, `docs/index.md` and
  `docs/getting-started.md` for anything that shows a version or a number.
- The decisions waiting for review: `docs/decisions.md` ("Made in v3") stays as is for the user.
- Build the site (`tools/docs/build_site.sh`) and check every page renders and every link works
  before the release.

### v3.9c The v3.0.0 release, with automatic publishing (last)

The user asked (2026-12-29) for the last session to complete v3.0, with the packages released
again and **published automatically** from now on. Show the user the plan and get a yes before
tagging or publishing (v3.2). How 2.2.0 was released is in section 7.12 ("How 2.2.0 was
published"); for 3.0.0:

1. `python3 tools/release/set_version.py 3.0.0` (every manifest), the release notes, and a
   release build's tests and `tools/verify.sh`.
2. **Automatic publishing** (`.github/workflows/release.yml` already has the jobs
   `npm-publish` and `crates-publish`, run on a `v*` tag only when the repository variables
   `NPM_TRUSTED_PUBLISHING` / `CRATES_TRUSTED_PUBLISHING` are `"true"`; PyPI already publishes
   through trusted publishing, environment `pypi`). As of 2026-12-29 **neither variable exists**
   (`gh variable list` is empty) and only the environments `pypi` and `github-pages` do. To turn
   it on:
   - the user (it needs their accounts) adds a trusted publisher on npmjs.com for
     `@once-1296/mapsql` (GitHub Actions, repository `Once-1296/Custom_SQL_Journey`, workflow
     `release.yml`, environment `npm`) and on crates.io for `mapsql` and `mapsql-sys` (the same,
     environment `crates-io`). **npm's was added on 2026-12-29** (permissions: npm publish, npm
     stage publish), status "Pending validation": npm wants one publish through it before
     2026-12-31 12:29 UTC, which v3.0.0 won't make. Before tagging, ask the user to look at it
     on the package's settings page: if it lapsed, they delete it and add it again with the same
     fields; the release's first publish validates it. **crates.io's were added on 2026-12-29** for
     `mapsql` and `mapsql-sys` (crates.io warned that `release.yml` isn't on the default branch,
     `main`, which only has the stub `ci.yml`: harmless, since a tag runs the workflow from the
     tagged commit and the token names the repository, workflow and environment);
   - the agent creates the environments (`gh api -X PUT
     repos/Once-1296/Custom_SQL_Journey/environments/npm`, and `.../crates-io`) and sets the
     variables (`gh variable set NPM_TRUSTED_PUBLISHING --body true`, the same for
     `CRATES_TRUSTED_PUBLISHING`) once the user says the publishers are added;
   - `release.yml`'s npm job runs `npm install -g npm@latest` (trusted publishing needs npm
     11.5 or later) and publishes the workflow's `npm` artifact; the crates job uses
     `rust-lang/crates-io-auth-action`. Check both before the tag, e.g. with a dry run
     (`workflow_dispatch` only builds).
3. As for 2.2.0: a `releases/v_3_0_0` branch from the last v3 branch, the Go amalgamation
   committed on it (`git add -f bindings/go/mapsql_amalgamation.cpp bindings/go/mapsql.h
   bindings/go/LICENSE.md` after `tools/package/prepare.py`), tags `v3.0.0` and
   `bindings/go/v3.0.0` on that commit, pushed. **Go module path**: a v3 major version means
   `.../bindings/go/v3` in `go.mod` (Go's rule for v2+), with its imports, tests and examples;
   ask the user whether to make that change or keep the module at v2 with a v2.x tag.
4. The workflow drafts the GitHub release and publishes PyPI, npm and crates.io; the user looks
   over and publishes the draft. Check each registry with a clean install (pip, npm, cargo, go).
5. The site: `tools/docs/build_site.sh deploy 3.0` (root → `/latest/`, keep 2.2 and 1.0 in the
   picker). `main`: ask the user what goes there (for 2.2.0 nothing was merged).
6. Branches: keep `main`, `gh-pages`, `releases/v_1_0_2`, `releases/v_2_2_0`,
   `releases/v_3_0_0` and 2–3 v3 branches (or none, if the release branch holds them all; ask).

### v3.10 Lessons from these sessions

- (2026-12-29, Part 9) Run a real-data suite at a small scale first: the ratio to SQLite at
  TPC-H SF 0.01 picked out every query that times out at SF10 (1,000× SQLite = quadratic).
- Profile a slow load before guessing: `perf record -p PID` on the running driver showed binding
  and planning on every row (a DECIMAL's type changed with its digits), a 2× fix.
- Fewer allocations isn't faster by itself: recycling a result took a lookup from 5 allocations
  to 0 and its instructions down 0.03%, while other workloads rose 1.5–2%. Measure instructions.
- One pass of a query is biased by the page cache (the first engine run warms it for the next);
  use two passes and the best.
- `pkill -f` matched this session's own shell again (it killed the waiting loop with the job):
  kill by PID from `ps -eo pid,args`.
- ES modules ignore `NODE_PATH`: run `test_calcs.mjs` from a copy beside the `node_modules` that
  holds d3.
- GCC 16 at -O2 can warn (`-Warray-bounds`) about a call it speculatively devirtualizes on the
  wrong object (`FaultInjectingFile` over a `MemoryFile` in `wal_test.cpp`): build the inner
  object in a non-inlined helper.
- (2026-12-29) Kept buffers rotate: a result chunk goes operator → emitter → the session's batch
  and comes back three runs later, so a test of reuse must run a kept plan at least 4–5 times
  with the telling case (no rows, NULLs) late (see `PlanCacheTest.AKept*`); mutation-check it.
- DHAT's JSON: `tbk` is blocks (allocations), `tb` bytes. Cachegrind counts no kernel time, so
  syscall savings need a direct timing (many rounds) instead.
- The bench's "update by key" and "insert, one commit for all" are I/O-timing noise (ranges of
  2–5×); time updates with `mapsql_profile --workload update` instead.
- A 1–2% change is below the wall-clock noise: prove it with instruction counts.

- Measure noise before believing a regression: A/B the old and new binaries interleaved, best of
  two; most single-run "regressions" were fsync or checkpoint timing.
- Parallel scans help only narrow column-format groups; row and PAX scans lost on several threads.
- `pkill -f PATTERN` and `pgrep -f PATTERN` in a loop match their own shell's command line when
  it contains PATTERN: kill by PID, or use `pgrep -x`.
- `std::unordered_map::clear()` costs the bucket count even when empty; GCC 14 may not inline a
  `std::unique_ptr` destructor that GCC 16 does.
- The amalgamation inlines each header where first included: don't wrap whole `.cpp` files in
  `#ifdef`s that a header might first appear inside.
- (2026-12-30, session B) A query 100× slower at 10× the data, and as slow warm as cold, is
  contention, not the algorithm: sample stacks first (`eu-stack` with the ptracer preload,
  v3.8f). Q19's "join" was the buffer pool holding its mutex across `pread`.
- Moving code into a template's slow path can stop GCC 14 inlining the fast one: keep the
  one-thread path in its own small function and the rest out of line, and check under GCC 14.
- A vector that keeps spare elements past its size needs its own copy, or every copy pays
  for the spares.

### v3.11 Clean-up at the end

- Remove this session's worktrees: `git worktree list`, then `git worktree remove --force` each
  one outside the repo (ones under `/tmp/claude-1000/`), and `git worktree prune`.
- Delete `/mnt/test_bench/mapsql-v3/` after Part 9.5 (the user's choice, 2026-12-29), and stop
  the benchmark's PostgreSQL cluster first if it runs (`pg_ctl -D
  /mnt/test_bench/mapsql-v3/postgres -m fast stop`; the user's own PostgreSQL in
  `/var/lib/postgres/data` is theirs: leave it). This session's worktrees are under
  `/tmp/claude-1000/.../eebbe2d8-.../scratchpad/wt/` (`p6`, `p8`): `git worktree prune` after a
  reboot, else `git worktree remove --force`.
- Stop the sleep blocker when v3.0 is released: `systemd-inhibit --list` shows "MapSQL v3
  parts 1-10" with its PID; `kill` that PID (not `pkill -f`, which matches its own shell).
- Old worktrees from the parts 1–6 session are listed by `git worktree list` (under
  `/tmp/claude-1000/.../6a79ce13-.../scratchpad/wt/` and `/tmp/claude-1000/p3`); `/tmp` is tmpfs,
  so after the reboot they are gone: just run `git worktree prune`. The Part 6 bench binary went
  with them (`build/benchdata/gate7/p7-mapsql_bench` and `gate8/p8-mapsql_bench` are on disk).
- Report to the user: what each part did, the gates' numbers, the dashboard link, and the
  decisions waiting for their review in `docs/decisions.md`.

---

## 0. First steps (v2 reference)


1. For v2's code as released: `git switch releases/v_2_2_0` (or the tags `v2.0.0`, `v2.1.0`,
   `v2.2.0`; the v2 part branches were deleted on 2026-12-28, their commits are all in
   `releases/v_2_2_0` and the v3 branches). For current work, see section v3.
2. Build and test: `cmake --preset dev && cmake --build --preset dev && ctest --preset dev`
   (about 970 tests; the first configure downloads GoogleTest and SQLite). The bindings build when
   their tools are installed: Python 3.11+ with headers, Node, Go, and Rust (cargo). Run
   `tools/verify.sh` before every commit (about fifteen minutes).
3. The site: `pip install mkdocs-material mike`, then `tools/docs/build_site.sh` (build) or
   `tools/docs/build_site.sh deploy 2.2` (publish to `gh-pages`; the root
   opens `/latest/`, v1 is `/1.0/`). Its charts are
   made at build time from `docs/results/*.json` (`tools/docs/charts.py`, through the hook in
   `tools/docs/hooks.py`). The release downloads: `.github/workflows/release.yml` on a tag, or
   `tools/release/make_bundle.py` by hand from a release build.
   The packages: `tools/package/prepare.py` puts the amalgamation into each binding, after which
   `pip install ./bindings/python`, `npm pack` in `bindings/node`, `cargo package` in
   `bindings/rust` and `go test` in `bindings/go` build them as users get them.
4. Part 13 is done on `v2/part_13` (section 7.12); its decisions wait for review in the
   bindings and server chapters ("Decisions pending review (Part 13)"), as Part 12's do in
   `ROADMAP.md`. Nothing is planned after it (section 10). Ask before a release, a tag, a site
   deploy, a package upload or a new branch.

## 1. The project and the people

**Custom SQL Journey** is the user's educational C++ database. v1 (`bsql`, "basic SQL") is
finished and lives on `main`. **v2, named MapSQL**, is a from-scratch rewrite aimed at real use.
Its distinctive feature: **each table's physical storage layout is chosen by a small JSON file (a
layout map)**, from row-oriented through hybrid column groups and PAX to column-oriented, while
queries stay plain SQL.

v2 goals, as the user set them: common DDL, DML, DCL and queries; ACID transactions; CRUD;
embedded *and* client–server modes from one C API; lightweight bindings for C, C++, Python,
JavaScript/TypeScript (Node, Bun, Deno), Rust and Go, each with a guide; detailed language docs;
large-scale randomized testing.

### The user

- GitHub `Once-1296`. An IT student whose strongest language is C++. Learning-driven: they want to
  understand trade-offs, so explain *why*, not only *what*. Use **they/them**.
- **Never edit `documentation/`.** It is the user's LaTeX book, carried over from v1; they write
  its chapters themselves.
- **Pushing** (v3): see section v3.2. Pushing CI fixes to pushed branches is fine. Never open
  pull requests or change `main` unless asked. (On 2026-12-24 the user approved one change to
  `main`: a stub `.github/workflows/ci.yml`, see section 3.) Each part branches from the previous
  one.
- The user's email is for identifying them only (e.g. git authorship). Never put it in requests to
  outside services.
- Commit messages: a short imperative subject, a body explaining what and why, then exactly:

  ```
  Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>
  ```

  (If a newer system reminder gives different attribution lines, follow the reminder. The
  commits of 2026-12-25 from the security fixes on carry only the line above.)

### How the work is split

**Claude builds and writes the tests; the user reviews the tests**, which act as the spec. So:

- Keep tests readable and declarative where possible: golden files over C++ assertions, one
  behavior per test, test names that read as sentences. Table-style C++ tests (one `EXPECT_EQ` per
  example, printing values as `TYPE value`) work well for low-level functions; see
  `tests/unit/types/number_test.cpp`.
- Every error path gets a negative test with its exact message.
- Decisions the user hasn't reviewed go into a **"Decisions pending review"** table at the end of
  the relevant doc chapter (with the alternatives and the reason). Don't silently change an
  accepted decision; propose changes.

---

## 2. Decisions

### Accepted by the user

| Topic | Decision |
|---|---|
| Name | MapSQL. Namespace `mapsql`, C prefix `mapsql_`, shell `mapsql`, server `mapsqld`. PyPI and crates.io: `mapsql`. npm refused `mapsql` (too close to `mssql`/`mysql`): the package is `@once-1296/mapsql`. |
| Deployment | Embedded and client–server, both from the start (one C API; URIs `file:…` or `mapsql://user@host:port/db`). |
| Language | Standard SQL plus a scripting layer (variables, IF, WHILE, FOR, functions, procedures). |
| Layout JSON | Physical layout only. Columns, types and constraints stay in SQL. The JSON is validated and copied into the catalog, so the database file is self-contained. |
| Lexical structure | `docs/reference/lexical-structure.md` in full, including: `^` is bitwise XOR and `**` is power (Python style, with a `POWER()` function too). |
| CRTP | "CRTP (for uptr)" means the Curiously Recurring Template Pattern for class hierarchies owned through `std::unique_ptr`: a CRTP base gives each derived class its boilerplate, such as a `Clone()` returning `std::unique_ptr` and the `Kind` behind `classof`. Now used for bound expressions and plan nodes (section 4.4). |
| SQLite in tests | Approved: the test build may build SQLite for differential testing. The core library stays dependency-free. |
| CI | `.github/workflows/ci.yml` runs on every pushed branch and on pull requests: Linux GCC (Debug, ASan), Linux Clang (ASan), macOS and Windows MSVC. |
| Engineering wish list | Pratt parser, CRTP, lexer lookahead, cache testing, negative tests, a delimiter-based CLI, `switch` over if/else chains, `.h` + `.cpp`, string interning, red-green tree, struct tagging, LLVM-style RTTI. Status in section 8. |

### Accepted at the Part 4 check-in (2026-12-24)

The user accepted, as written, every decision Parts 1–3 made without a review stop; each chapter's
"Decisions" table lists them (expressions, types, statements, layouts, storage, plus the parser's
200-level nesting limit and the error codes). They also chose:

| Topic | Decision |
|---|---|
| Shell output | A psql-style table by default, plus `.mode csv\|json`. `NULL` prints as `NULL`, changeable with `.nullvalue TEXT`. |
| Row IDs | An UPDATE gives the row a new ID (delete + append), and IDs never appear in SQL, so stable IDs can come later without changing any query (`docs/internals/storage.md`). |
| NULL order | `NULL` sorts as the smallest value: first ascending, last descending, as in SQLite. `NULLS FIRST`/`NULLS LAST` override it (`docs/reference/types.md`). |

### Pending review (made in Part 4)

Every decision Part 4 made without a review stop is in a **"Decisions pending review" table at the
end of its chapter**: `docs/reference/functions.md` (the functions and aggregates),
`docs/reference/types.md` (number printing, negative zero, text-to-number
casts, the NULL type, DECIMAL result types, exact comparisons, CAST(BOOLEAN AS TEXT), shifts,
`**`, float division by zero, LIKE escapes, what AND/OR/CASE/IN evaluate, nullif's type,
compensated float sums) and `docs/reference/statements.md` (INTERSECT/EXCEPT ALL, select-item
names, GROUP BY/ORDER BY by alias and position, LIMIT NULL, USING columns in `*`, INSERT/UPDATE
value conversions, all-or-nothing changes, constraints, views, ALTER TABLE). Add new ones there.

## 3. What exists

| Part | Branch | State |
|---|---|---|
| 1. Foundations and parser | `v2/part_1` | Done |
| 2. Storage v2 | `v2/part_2` | Done |
| 3. Layout maps and catalog | `v2/part_3` | Done; CI green on all five platforms |
| 4. Query engine | `v2/part_4` (from `v2/part_3`) | **Done** (reviewed 2026-12-26) |
| 5. Scripting runtime | `v2/part_5` (from `v2/part_4`) | **Done** (reviewed 2026-12-26) |
| 6. C API, wire protocol, server | `v2/part_6` (from `v2/part_5`) | **Done** (reviewed 2026-12-26) |
| 7. Language bindings | `v2/part_7` (from `v2/part_6`) | **Done** (reviewed 2026-12-26); Windows builds C, C++ and Python only |
| 8. Indexes | `v2/part_8` (from `v2/part_7`) | **Done** (reviewed 2026-12-26) |
| 9. Transactions | `v2/part_9` (from `v2/part_8`) | **Done** (reviewed 2026-12-26) |
| 10. Access control | `v2/part_10` (from `v2/part_9`) | **Done**; done-when met (section 7.9) |
| 11. Hardening and v2.0 | `v2/part_11` (from `v2/part_10`) | **Done, released as v2.0.0** (section 7.10) |

**About 910 tests** pass on `v2/part_8` with no warnings in Debug (`-Werror`), ASan + UBSan (GCC
and Clang) and Release. The six security commits on `v2/part_7` (`fcd5df8a`..`a4732843`) are
local: the protocol is now version 2 (encrypted), so the C suite, the bindings and the examples
all run through the encryption. CI hasn't seen any of it yet: the first push will run it on all
five platforms, and Windows socket and file code (non-blocking sockets, `0600` files) has only
been compiled there before.

**CI works.** The workflow was never started by pushes until a copy of it existed on the default
branch: GitHub created no Actions check suite at all for pushes to the v2 branches. With the
user's approval, `main` got a stub `.github/workflows/ci.yml` (commit `2ae80b24`, `workflow_dispatch`
only, so nothing runs on `main` by itself). Since then pushes to v2 branches start the real
workflow from the branch's own `ci.yml`, and `gh workflow run ci.yml --ref <branch>` starts it by
hand. The first runs found and fixed three portability bugs on `v2/part_3`: Apple's libc++ has no
floating-point `std::from_chars` (now `common/float_text.h`), MSVC's old preprocessor mangled raw
strings in macro arguments (now `/Zc:preprocessor`), and Windows can't delete an open file (a test
fix). `v2/part_3` is green on Linux GCC, Linux GCC and Clang with sanitizers, macOS and MSVC.
`v2/part_4` has never been through CI (it isn't pushed).

### Repository map

```
CMakeLists.txt, CMakePresets.json   presets: dev, release, asan, asan-clang, fuzz (Clang)
cmake/MapsqlOptions.cmake           warnings, no-RTTI, sanitizers, fuzzer flags (per target)
ROADMAP.md                          the plan, decisions, and per-part status
HANDOFF.md                          this file
docs/
  index.md                          docs home
  reference/lexical-structure.md    tokens
  reference/expressions.md          precedence and expression forms
  reference/types.md                types, NULL, conversions, operators (+ Part 4 pending review)
  reference/statements.md           full grammar incl. scripting
  reference/layouts.md              layout maps (its JSON examples are tested)
  internals/storage.md              byte-level file format
  layout.schema.json                JSON Schema for layout maps
documentation/                      THE USER'S BOOK: never edit
src/
  common/   status.h (Status with an optional SourceSpan, Result<T>, ErrorCode, macros)
            strong_id.h   casting.h (isa/cast/dyn_cast)   arena.h   interner.h   utf8.h
            source_text.h (SourceSpan, LineIndex)   diagnostic.h (RenderDiagnostic)   crc32c.h
            endian.h   json.h   version.h
            float_text.h (ParseFloatText: strtod without the locale's decimal point)
            checked_math.h (CheckedAdd/Subtract/Multiply/Negate on int64)
            sql_text.h (QuoteSqlString, TextForMessage)   uint128.h (portable UInt128)
            crypto.h (SHA-256, HMAC, PBKDF2, randomness)   scram.h (SCRAM-SHA-256, channel binding)
            x25519.h   chacha20_poly1305.h   (the encryption's primitives, RFC-checked)
  net/      socket.h (non-blocking)   protocol.h (frames, TakeFrame)   byte_queue.h
            noise.h (Noise NX handshake)   secure_channel.h (records; the client's SecureStream)
  server/   server.h (the poll loop)   server_connection.h (one connection, no socket; limits)
  index/    key.h (order-preserving keys)   btree.h   hash_index.h (linear hashing)
            table_index.h (TableIndex: BTreeIndex, HashTableIndex, ZoneMapIndex)
  parser/   token_kinds.def, token.h, lexer.h      lossless lexer with trivia tokens
            node_kinds.def, syntax_tree.h           red-green tree, GreenBuilder, DumpTree
            parser.h                                ParseScript, ParseExpression (Pratt + RD)
            ast.h                                   typed views over syntax nodes, Parenthesize()
  types/    type.h (TypeId, LogicalType)   value.h (Value)
            number.h (literals, CAST from text, numeric conversions, PowerOf, RoundFloat,
                      FormatDecimal/FormatDouble)
            datetime.h (civil dates, Format*/Parse* for DATE, TIME, TIMESTAMP)
  storage/  file.h   page.h   page_file.h   buffer_pool.h   pager.h   slotted_page.h
            overflow.h   value_codec.h   record.h
  layout/   layout.h (Layout, ParseLayout, BuiltInLayout, LayoutToJson)
  table/    column_page.h   table_store.h (TableStore, RowId, RowBatch)
  catalog/  database.h (Database, Table, TableSchema, ColumnSchema, ConstraintSchema, ViewSchema,
            RewriteTable, RenameTable)
  binder/   bound_expr.h (bound expressions, CRTP)   type_rules.h (widening, operator types)
            expression_binder.h (ExpressionBinder, ExpressionScope, MakeBinary, ImplicitCast)
            binder.h (Binder: queries, INSERT, UPDATE, DELETE → plans)
  planner/  logical_plan.h (plan nodes, CRTP, ExplainPlan)   optimizer.h (Optimize)
  execution/ vector.h (Vector, DataChunk, Selection, AppendKey, CompareRows)
            cast.h (CanCast, CastVector, CastValue)   functions.h (scalar functions, aggregates)
            expression_executor.h (ExpressionEvaluator, ExecutionContext, EvaluateConstant)
            executor.h (physical operators, RunPlan)
  engine/   session.h (Session, StatementResult, ResultSink): every statement goes through
            interpreter.h (Interpreter: scripts, variables, functions and procedures)
            changes.h (ChangeApplier: constraints and foreign key actions for each change)
tools/cli/  shell.h/.cpp (RunShell, testable), main.cpp (`mapsql [FILE] [-c TEXT]`)
tools/verify.sh                     format check + 4 build configurations; run before every commit
tests/
  CMakeLists.txt                    one binary, mapsql_unit_tests; GoogleTest 1.17.0 via FetchContent
  support/   expect_assert.h   random.h (TestSeed, TestScale)   golden.h (case files)
             tree_checks.h   bytes.h   fault_injecting_file.h   random_values.h
  lexer/*.test, parser/*.test       golden cases (format in their README.md)
  expressions/*.test                one expression per line → `TYPE value` (README.md)
  sql/*.test                        sqllogictest files, each run once per layout (README.md)
  unit/differential/                the SQLite differential test (SQLite built for tests only)
  unit/<module>/*_test.cpp          mirrors src/
  fuzz/                             parser and JSON fuzzers, dictionaries
```

---

## 4. How it fits together

```
SQL text ──Lex──▶ tokens ──ParseScript──▶ SyntaxTree (red-green) ──ast:: views──▶ Session::Execute
                                                                                     │
       Part 4: Binder ──▶ LogicalPlan ──▶ Optimizer ──▶ Executor (vectorized operators)
                                                                                     │
              Database ── catalog (system tables mapsql_tables, mapsql_columns)
                 │
               Table ── TableStore ── row groups ── blocks: row-format (RecordFormat in SlottedPages)
                 │                                      or column-format (ColumnPage mini-pages)
                 ▼
               Pager ── BufferPool (CLOCK, guards) ── PageFile (CRC-32C) ── File (OS or memory)
```

### 4.1 Parser (Part 1)

- `ParseScript(text)` returns a `Result<SyntaxTree>`: it fails only for texts of 4 GiB or more.
  Syntax errors are `tree.Diagnostics()`. The parser recovers (panic mode at `;` and block ends),
  so a tree always exists and rebuilds the input byte for byte.
- `tree.EndedEarly()` says the text ran out mid-statement (the shell uses it to wait for more lines).
- Walk statements with `ast::Script(tree.Root()).Statements()`. Each is a `const SyntaxNode*` whose
  `Kind()` is a `NodeKind` (see `src/parser/node_kinds.def` for all ~120 kinds).
- Typed views (rust-analyzer style): `ast::SelectCore core(node)`, or
  `ast::BinaryExpr::Cast(node)` returning `std::optional`. `isa<ast::Expr>(node)` works through
  `classof`. Views exist for names, every expression kind, `SelectCore`, `SelectItem`, `Query`,
  `OrderItem`, `CreateTableStmt`, `ColumnDef`, `LayoutClause`, `InsertStmt`, `UpdateStmt`,
  `Assignment`, `DeleteStmt`, `SetLayout`, `DropTableStmt`, `AlterTableStmt` and `ShowStmt`.
  **Missing views the binder will need** (add them in `ast.h`/`ast.cpp` with `MAPSQL_AST_VIEW`):
  the FROM-clause nodes (`TableRef`, `SubqueryRef`, `Join`, `ParenJoin`, `OnClause`,
  `UsingClause`), `SetOperation`, `ValuesCore`/`Row`, `ParenQuery`, `WithClause`/`Cte`,
  `ReturningClause`, `TruncateStmt`, `ExplainStmt`, the constraint nodes and the ALTER actions.
  Dump a tree to see the child layout: `printf '.ast on\nSELECT 1 + 2;\n' | build/dev/tools/cli/mapsql`.
- `ast::Name::Value()` folds unquoted names to lower case and unquotes quoted ones. Literal text is
  raw (`'it''s'`); `UnquoteString`/`DecodeBlob` in `token.h` decode. Numbers go through
  `NumericLiteral(text, negative)` (section 4.4). A minus before a number is a separate
  `prefix-expr` node: the binder folds it (pass `negative = true`), which is how
  `-9223372036854775808` fits.
- `ast::Parenthesize(node)` prints an expression fully parenthesized.

### 4.2 Storage (Part 2)

- `Pager::Create(file, {page_size, cache_pages})` / `Pager::Open(file, options)`. `Allocate(type)`
  returns a `WriteGuard` (zeroed page with its type set); `Free(id)`; `Read(id[, expected_type])`
  and `Write(id[, expected_type])` return guards; `Root(slot)`/`SetRoot(slot, id)` are 16 header
  slots (the catalog uses 0 and 1); `Flush()` writes dirty pages, syncs, writes the header, syncs.
- Guards pin pages. One `WriteGuard` or many `ReadGuard`s per page, enforced by `assert` (a pool
  belongs to one connection). Keep few pages pinned: a pinned-out pool returns
  `kResourceExhausted`. Since Part 9 the pager sits on a shared `PageStore` and a write-ahead log
  (section 7.8); `Flush()` is `Commit()`.
- Bad page IDs, checksums, types or inconsistent structures are `kCorruption` with messages
  starting "the database file is damaged: …". Asserts are only for MapSQL bugs.
- `RecordFormat`, `SlottedPage`, overflow chains and `value_codec.h` are building blocks;
  `docs/internals/storage.md` has every byte layout.
- `LogicalType::FromSql(name, args)` and `LogicalType::Parse(ToString())`; `Value` is a single
  value (NULL-able, with its type); `IsStorableAs(value, column_type)` is the storage type check.

### 4.3 Layouts, tables and the catalog (Part 3)

- `ParseLayout(json, column_names)` → `Layout{kind, row_group_size, groups, encodings}`.
  `BuiltInLayout("column", n)`, `RowLayout(n)`, `LayoutToJsonText(layout, names, pretty)`.
- `TableStore`: `Append(row) → RowId`, `Delete(id)`, `IsLive(id)`, `Get(id, columns, out)`,
  `ReadRowGroup(index, columns, RowBatch&)` (live row IDs plus one `std::vector<Value>` per
  requested column: **the scan operator's source**, one row group per batch), `Scan`, `Truncate`,
  `Drop`, `RowGroupCount()`. `RowId = row_group × row_group_size + position`.
- `Database::Create/Open/OpenPath/InMemory`; `CreateTable(TableSchema, Layout)`, `DropTable`,
  `FindTable`, `Tables()`, `ChangeLayout` (rewrites; **row IDs change**), `LayoutJson`, `Flush()`.
- `Table`: `Columns()`, `FindColumn(name)`, `CheckRow(row)` (count, type, NOT NULL, VARCHAR
  length, DECIMAL precision; never converts), `Insert`, `Delete`, `Update` (**returns a new
  RowId**), `Get`, `Scan`, `Truncate`, `RowCount()`, `Store()`.
- `ColumnSchema{name, type, not_null, default_sql}`: `default_sql` is the DEFAULT expression's SQL
  text; parse it with `ParseExpression` and bind it when inserting.
- `Session(database).Execute(statement)` runs CREATE TABLE, DROP TABLE, ALTER TABLE … SET LAYOUT
  and SHOW; everything else returns `kNotSupported` naming its part (`NotSupported()` in
  `session.cpp`). It flushes after each statement that changes something. `Session::Run(sql)`
  parses and runs a script.
- The shell prints `StatementResult` rows as aligned tables and `text` as is; errors go to stderr
  as `error: …`, syntax errors rustc-style with the source line.

### 4.4 The query engine (Part 4)

A statement flows: `Session::Execute` → `Binder` (names, types) → `Optimize` → `RunPlan`
(operators) → `StatementResult` (typed `Value` rows, a changed-row count, text).

- **Numbers and dates**: `types/number.h` reads, converts and writes numbers (literals, CAST from
  text, conversions with rounding and range errors, `DivideDecimal`, `OutOfRangeError`);
  `types/datetime.h` dates and times.
- **Batches** (`execution/vector.h`): a `Vector` is one column (NULL flags plus int64, double or
  string storage by `PhysicalOf(type)`; accessors assert the physical type); a `DataChunk` is a
  batch; a `Selection` the rows an operation computes. Rows outside it are unspecified.
- **Bound expressions** (`binder/bound_expr.h`): CRTP classes (`BoundExprNode<Derived, Kind>`
  supplies `classof` and `Clone()`). Column references are `ColumnBinding`s (table index, column)
  with a depth for correlated references.
- **Expression binder** (`binder/expression_binder.h`): literals (a minus folds into a number),
  operators through `type_rules.h` with implicit `BoundCast`s, CAST, CASE, BETWEEN, IN, LIKE, IS,
  functions, aggregates; rewrites BETWEEN, simple CASE, coalesce, nullif and typeof. Names and
  subqueries go through `ExpressionScope`. Errors carry spans.
- **Evaluator** (`execution/expression_executor.h`): a node tree per expression; AND/OR/CASE/IN
  evaluate parts only for the rows that reach them; exact DECIMAL arithmetic (128-bit products,
  long division); LIKE with a compiled-pattern cache; subqueries through `ExecutionContext`
  (uncorrelated run once; correlated once per row, with the row pushed as an `OuterRow`).
- **Query binder** (`binder/binder.h`): `QueryScope` per SELECT; names search the FROM entries,
  then enclosing queries (depth + 1 per subquery level; derived tables skip their siblings).
  Correlation is tracked per subquery level (`QueryBinder::MarkCorrelated`). FROM → WHERE →
  Aggregate (GROUP BY items and aggregates become columns, deduplicated with `Equals`; correlated
  subqueries' references are rewritten too) → HAVING → Project (with hidden ORDER BY columns) →
  DISTINCT → Sort → Limit. CTEs and derived tables are wrapped in a Project with a fresh table
  index. INSERT/UPDATE/DELETE bind to `InsertPlan`/`UpdatePlan`/`DeletePlan` (UPDATE and DELETE
  scan `[rowid, columns…]`), with RETURNING as a Project on top.
- **Optimizer** (`planner/optimizer.h`): constant folding (only when it succeeds), predicate
  pushdown (projections, sorts, DISTINCT, group columns below aggregates, join sides as the join
  kind allows, scans), cross → inner joins, projection pushdown into scans. `UsedBindings` counts
  correlated subqueries' references to the outer row.
- **Executor** (`execution/executor.h`): scan (one row group per batch, pushed filters), values,
  single row, filter, project, join (hash join on equi-keys with the same key encoding, otherwise
  nested loop; every join kind), hash aggregate (DISTINCT aggregates, compensated float sums),
  sort, limit, distinct, set operations, and `ChangeOperator` for INSERT/UPDATE/DELETE (reads and
  checks every row before changing any: no Halloween problem, no half-applied statement).
- **Constraints** (`engine/changes.h`): the executor's change operator hands every collected row
  to `ChangeApplier` (through a `ChangeHandler` passed to `RunPlan`), which records the change,
  applies foreign key actions to a fixpoint, checks each changed table's final state (CheckRow,
  CHECK via `BindRowExpression`, PRIMARY KEY/UNIQUE key sets, references), then writes. Tables
  without constraints or references take a fast path. Keys compare by meaning (`KeyOf`).
- **Catalog**: four system tables now: `mapsql_tables`, `mapsql_columns`, `mapsql_constraints`
  (root slot 2) and `mapsql_views` (slot 3); the last two are created when an older file is
  opened. `RewriteTable` is the one path for ALTER TABLE's column changes (copies and checks rows,
  adjusts the layout, moves other tables' foreign keys).
- **Session**: queries, INSERT/UPDATE/DELETE with RETURNING ("INSERT 3"), TRUNCATE, EXPLAIN (one
  row per plan node), CREATE/DROP VIEW, every ALTER TABLE action, plus Part 3's statements.
  `SetDefaultLayout` picks the layout of tables created without one (the SQL tests run every file
  under row, column and pax).
- **Shell**: prints typed rows (NULL as `NULL` or `.nullvalue`), `.mode table|csv|json`, `.read`,
  `.tables`, `.schema` (statements that rebuild the tables); errors with spans render like syntax
  errors, with the line in the input or file.

## 5. Conventions

Read `CONTRIBUTING.md`; the key points:

- C++20, no third-party dependencies in `src/`. `.h` + `.cpp`, `#pragma once`, everything in
  `namespace mapsql`, file-local helpers in an anonymous namespace.
- Names: `PascalCase` types and functions, `snake_case` variables, `snake_case_` members,
  `kPascalCase` constants and enumerators.
- **Errors are values**: `Status` / `Result<T>` (both `[[nodiscard]]`), with
  `MAPSQL_RETURN_IF_ERROR(expr)` and `MAPSQL_ASSIGN_OR_RETURN(lhs, expr)` (once per line). No
  exceptions for control flow. `assert` only for invariants a MapSQL bug could break; anything a
  user, query or file can trigger returns a Status.
- Error codes (`src/common/status.h`): kSyntaxError, kNotFound, kAlreadyExists, kTypeError,
  kDataError, kConstraintViolation, kIoError, kCorruption, kBusy, kPermissionDenied,
  kInvalidArgument, kNotSupported, kInternal, kResourceExhausted. The numbers become ABI in Part 6.
- Messages are plain English sentences in lower case without a final period, quoting SQL with
  backticks: "expected `,` or `)`, found `FROM`", "there is no table orders". User data in
  messages goes through `TextForMessage` (a quoted literal, shortened to 40 characters).
- **No C++ RTTI** (`-fno-rtti` everywhere, GoogleTest included): `Kind` tags with `classof` and
  `isa`/`cast`/`dyn_cast` from `common/casting.h`. Virtual functions are fine.
- Prefer `switch` over if/else chains on enums (the user asked for it).
- Strict warnings with `-Werror` in dev and asan; variables used only in `assert` need
  `[[maybe_unused]]`. `__int128` needs `__extension__ typedef __int128 Int128;` under
  `-Wpedantic`, and only exists on GCC/Clang (tests guard it with `__SIZEOF_INT128__`).
- **Portability rules learned from CI**: no floating-point `std::from_chars` (use
  `ParseFloatText`); integer `from_chars` and floating `to_chars` are fine; don't delete a file
  that is still open; raw strings in macros are fine now (`/Zc:preprocessor`); use
  `common/checked_math.h` and `common/uint128.h` rather than compiler builtins or `__int128`.
- `clang-format` with the repo's `.clang-format` (Allman braces, 100 columns); `verify.sh` checks
  tracked *and untracked* files.
- X-macro `.def` files for token kinds and node kinds; `StrongId<Tag>` for IDs.

### Tests

- One GoogleTest binary; `gtest_discover_tests(... DISCOVERY_MODE PRE_TEST)` so new golden cases
  appear without a rebuild. Unit tests mirror `src/`. Name them `TEST(ThingTest,
  BehaviorAsASentence)`.
- **Golden files** (`tests/lexer/*.test`, `tests/parser/*.test`): cases `=== title [options]`,
  input, `---`, expected output; `tests/support/golden.h` loads them. No automatic update mode yet
  (`MAPSQL_UPDATE_GOLDEN=1` would be welcome).
- **Randomized tests** take `test::TestSeed()` (env `MAPSQL_TEST_SEED`, default 20261224), report
  it with `SCOPED_TRACE(test::DescribeSeed(seed))`, and scale with `test::TestScale()` (env
  `MAPSQL_TEST_SCALE`). Run long campaigns in a release build.
- **Model-based tests** (`PagerModelTest`, `SlottedPageModelTest`, `TableStoreModelTest`) and
  **property tests** (`LayoutEquivalenceTest`) are the patterns to follow.
- **Fault injection**: `tests/support/fault_injecting_file.h`, ready for Part 9.
- **Death tests**: `MAPSQL_EXPECT_ASSERT_FAILURE(stmt)` in a suite whose name ends in `DeathTest`.
- **Mutation checks**: after writing tests for a module, break the code in a few ways (one at a
  time) with a throwaway script (replace → build → run filtered tests → restore; keep it out of the
  repo) and confirm a test fails. In step 1 this found an untested case (`0.` as a literal).
- **Fuzzers** (`cmake --preset fuzz`, Clang): `mapsql_parser_fuzzer`, `mapsql_json_fuzzer`.

### Build and verify

```bash
cmake --preset dev && cmake --build --preset dev && ctest --preset dev
tools/verify.sh                 # before every commit: format + dev, asan, asan-clang, release
tools/verify.sh dev asan        # a subset
```

Verification takes about five minutes.

---

## 6. Known gaps and technical debt

- **Transactions, not yet** (Part 9 follow-ups): the bindings' helpers (section 7.8); a busy
  timeout instead of failing at once; a server that runs statements on threads (it still answers
  one request at a time); cursors over a snapshot instead of whole results; several processes on
  one file (a shared-memory index, like SQLite's `-shm`); per-table reloads instead of reloading
  the whole catalog when another connection commits.
- **Performance is not tuned**: `ReadRowGroup` decodes into `Value`s (a `std::string` per text
  value) before the scan fills Vectors; `Session` flushes (two fsyncs) after every changing
  statement; a `Vector` of strings copies each value.
- **The interner is still unused**: the binder compares names as `std::string`s; at this size it
  doesn't matter. Use `common/interner.h` when name lookups show up in a profile (or for Part 5's
  variable scopes).
- **Constraint checks** go through indexes since Part 8, except one case: deleting or re-keying a
  parent row reads the whole referencing table unless it has an index on the foreign key's
  columns (a decision pending review). ALTER TABLE still rewrites the table, and rebuilds every
  index, for every column change.
- **Row IDs change** on update, `ChangeLayout` and ALTER TABLE; `Table` keeps indexes in step, and
  rewrites rebuild them.
- **Indexes, not yet** (Part 8 follow-ups, none needed for its done-when): lookups with values from
  an outer query's row (correlated subqueries still scan), index nested-loop joins, `ORDER BY`
  read from a B+tree, statistics and cost-based choice (the rules are in `planner/optimizer.h`),
  zone maps for `IN`, hash indexes that shrink, keys longer than an eighth of a page (refused
  with a DataError; overflow pages could hold them).
- **Space comes back only through `VACUUM`** (Part 12): deletes leave free pages that later rows
  reuse, and the file shrinks only when `VACUUM` compacts it.
- **Whole results**: `mapsql_step` and the wire protocol hold a statement's whole result in
  memory (measured: 1,000,000 four-column rows take about 280 MB embedded and 560 MB through the
  server; the 1 GiB frame limit fails a `SELECT *` of about 11 million such rows). A cursor is
  the fix, best done with Part 9's snapshots.
- **Bindings on Windows in the CMake build**: only C, C++ and Python (release builds); the
  JavaScript, Go and Rust packages are built and tested on Windows by CI's packages job (section
  7.12), which is where Windows users get them from.
- **The server is still one thread**: group commit shares syncs (section 7.12), but a long
  statement holds up every client until it ends.

---

## 7. Part 4: status

ROADMAP Part 4: binder, logical plans, a rule-based optimizer, a vectorized executor; queries,
writes, schema with constraints, views, EXPLAIN, the full shell. **Done when** more than a million
random queries show zero differences against SQLite: **met** on 2026-12-25 (1,000,000 queries,
seeds 100–103 at `MAPSQL_TEST_SCALE=1250`, release build).

### 7.1 Done

`git log v2/part_3..v2/part_4`, after the check-in docs, step 1 and the groundwork:

1. Evaluate bound expressions over batches (fixed groundwork bugs in char_length and substr).
2. Bind expressions and specify them with golden tests (`tests/expressions/`).
3. Run queries and data changes end to end (query binder, executor, DML, session, `tests/sql/`).
4. Optimize plans and join on hash keys (`tests/sql/explain.test`).
5. Compare random queries with SQLite (`tests/unit/differential/`; found a Part 1 bug in
   `InExpr::Subquery()`, and led to compensated float sums).
6. Enforce PRIMARY KEY, UNIQUE, CHECK and FOREIGN KEY (`tests/sql/constraints.test`).
7. Add views and the remaining ALTER TABLE actions (`views.test`, `alter.test`).
8. Complete the shell (modes, NULL text, `.read`, `.tables`, `.schema`; file line numbers).
9. Docs: the functions chapter, status notes, ROADMAP, this file.

Golden files of every kind accept `MAPSQL_UPDATE_GOLDEN=1` (expression, lexer, parser and SQL
tests), which writes actual results into the files: write inputs, generate, then check every
output by hand against the docs before committing. The differential test prints its queries with
`MAPSQL_DIFFERENTIAL_SHOW=1`.

### 7.4 Part 5 (scripting), done

One commit, `Run scripts: variables, control flow, functions and procedures`:

- `engine/interpreter.h`: `Interpreter` implements `ScriptNames` (binder/expression_binder.h).
  `Session::Execute(statement, sink)` hands every statement to it; scripting statements run
  there, others go back to `Session::RunSimple` with the interpreter as their names. Variables
  live in `Frame`s (one per routine call, plus the session's) of block maps. FOR over a query runs
  the query node through `RunSimple` (a `kQuery` node binds directly).
- Binding: `Binder(database, names)`; `QueryScope::BindColumn` checks variables and FOR rows and
  enforces the column-or-variable ambiguity error. `Binder::BindExpression` binds a lone
  expression (LET, SET, IF, ...). `ConvertForAssignment` is the one set of assignment conversions
  (INSERT/UPDATE columns, variables, parameters, results).
- Functions: `BoundUserCall` (bound_expr.h), evaluated per row through
  `ExecutionContext::CallFunction`; the session sets the caller on every context it makes.
  Bodies are stored as text in `mapsql_routines` (root slot 4) and parsed once per text.
- Errors: `ErrorCode::kRaised` (15). Errors from inside a routine lose their span (it points into
  the body) and get "in the function f: " in front.
- Decisions: the user chose four (statements chapter, Decisions table); the rest are pending
  review at the end of that chapter.

### 7.5 Part 6 (C API, wire protocol, server), done

The commits on `v2/part_6`, in order:

- `engine/parameters.h`: SQLite-style parameter numbering; the binder asks
  `ScriptNames::Parameter(offset)` for a parameter's value (only at the top level of a script).
- `common/crypto.h` (SHA-256, HMAC, PBKDF2, OS randomness), `common/scram.h` (credentials, the
  auth message, proofs and signatures), users in `mapsql_users` (root slot 5) with
  `CREATE/ALTER/DROP USER`.
- `include/mapsql.h` and `src/capi/`: the C API over `client/connection.h`'s `Connection`
  (embedded: `OpenEmbedded`; remote: `client/remote.h`'s `OpenRemote`); `capi/uri.h` parses
  `file:`, `:memory:` and `mapsql://`. Every API function catches exceptions.
- `net/socket.h` (POSIX and Winsock), `net/protocol.h` (frames, values, results, errors;
  `docs/internals/protocol.md`), `server/server.h` (one thread, a session per connection,
  SCRAM login), `tools/server` (`mapsqld`).
- `tools/amalgamate/amalgamate.py` and the `mapsql_amalgamation` test target. **Keep helper names
  in anonymous namespaces unique across files**, or the amalgamation stops compiling (CI catches
  it: the C suite runs against it).
- Tests: `tests/capi/capi_test.c` (C, run four ways: library and amalgamation, embedded and
  server), `tests/unit/net/protocol_test.cpp`, `tests/unit/server/server_test.cpp`,
  `tests/sql/users.test`, crypto and SCRAM vectors.
- One PBKDF2 iteration count per database, in `mapsql_settings (name, value)` (root slot 6,
  created on open for older files); `DatabaseOptions::password_iterations` only applies to a new
  database, and a different one for an existing file is an error. `mapsqld FILE
  --password-iterations N` changes it (`Database::SetPasswordIterations`). The user chose this
  ("A+C") so login challenges can't tell real users from unknown names.
- Decisions: the user chose three (server chapter); the rest are pending review at the end of
  `docs/reference/c-api.md` and `server.md`. Windows socket code is built only in CI.

### 7.6 Part 7 (language bindings), done

The commits on `v2/part_7`, in order: a shared library, typed bindings and the C++ wrapper; the
shared example suite; Python; JavaScript; Go; Rust; CI toolchains. Everything is described in
`docs/reference/bindings.md`.

- **C API additions**: `mapsql_bind_typed` (a value of any type as text: how decimals and dates
  go in, since text never converts to them by itself), `mapsql_bind_parameter_name`,
  `mapsql_stmt_changes` (-1 for a statement that changes no rows). 40 functions now.
- **The build**: the sources compile once into the object library `mapsql_objects`, which makes
  `mapsql_core` (static) and `mapsql` (shared, exporting exactly the `MAPSQL_API` functions:
  hidden visibility plus `src/capi/exports.map`/`exports.txt`). The project declares C too.
  `MAPSQL_BUILD_BINDINGS` (on by default; off in the fuzz preset) adds `bindings/*`, each of which
  skips itself without its tools, on Windows (except Python in release builds) and in sanitizer
  builds (the interpreters aren't sanitized).
- **C++**: `include/mapsql.hpp`, header-only, namespace `mapsql::cpp`; tests in
  `tests/unit/cpp/wrapper_test.cpp`.
- **Python**: `bindings/python`, a C extension (`src/_mapsql.c`) plus DB-API in
  `mapsql/__init__.py`, staged into the build tree; `tests/test_mapsql.py` (unittest).
- **JavaScript**: `bindings/node`, a Node-API addon (`src/addon.c`) plus `index.js` and
  `index.d.ts`; `test/mapsql.test.js` (node:test).
- **Go**: `bindings/go`, cgo; `mapsql_static` build tag for tests; `CPATH`/`LIBRARY_PATH` carry
  the paths because cgo flags can't hold spaces (this checkout's path has one).
- **Rust**: `bindings/rust`, crates `mapsql-sys` (hand-written declarations; `static` feature)
  and `mapsql`; `cargo test` runs with `MAPSQL_LIB_DIR` and a target dir in the build tree.
- **Examples**: `examples/README.md` specifies the shop program, `examples/expected.txt` its
  output, `tools/examples/run_example.py` runs each language against a file and against a real
  `mapsqld` process. Tests `Example.<language>.<mode>`.
- Decisions: the user chose four (bindings chapter); the rest are pending review at the end of
  `docs/reference/bindings.md` and in the C API chapter's table.
- Fixed on the way, on `v2/part_6`: `windows.h` before `bcrypt.h`; `SendMessage`, which
  `windows.h` makes a macro, renamed `WriteMessage`; the server closes its database on Stop.

### 7.7 Part 8 (indexes), done

The commits on `v2/part_8`, in order: a B+tree; index keys and a hash index; the catalog side
(spec, `mapsql_indexes`, maintenance, DDL, layout maps); index selection; constraints through
indexes.

- **Structures** (`src/index/`): `btree.h` (byte-string keys to u64 values; root page fixed;
  nodes decoded whole, changed and written back; merge or rebalance below a quarter full; keys up
  to an eighth of a page), `hash_index.h` (linear hashing, a random seed per index), `key.h`
  (order-preserving encoding, NULL first, DESC flips the bytes, entries end with the row ID).
- **`TableIndex`** (`table_index.h`): `BTreeIndex`, `HashTableIndex` and `ZoneMapIndex` (a small
  table of per-row-group bounds) with `Add`/`Remove`/`Find`/`MayContain`. `Table::Insert`,
  `Update`, `Delete` and `Truncate` keep every index current; rewrites (`ChangeLayout`,
  `RewriteTable`) build new indexes with `PrepareIndexes` **before** replacing anything, then
  `InstallIndexes`. Constraint indexes skip the uniqueness check while built: the session's
  `CheckExistingRows` checks the rows and undoes an ALTER TABLE that breaks a key.
- **Catalog**: `mapsql_indexes` in root slot 7; a file without it gets it, and its keys' indexes,
  when it opens. `IndexConstraints` gives every PRIMARY KEY and UNIQUE a unique B+tree named after
  it (`FreeIndexName` adds a number if taken). Layout maps' `"indexes"` live in
  `Layout::indexes` (an optional list: absent means "leave them"), consumed by `CreateTable` and
  `ChangeLayout` and filled in by `LayoutJson`; never stored inside the layout JSON.
- **SQL**: `CREATE [UNIQUE] INDEX [IF NOT EXISTS] name ON t [USING btree|hash|zonemap] (col
  [ASC|DESC], ...)`, `DROP INDEX [IF EXISTS]`, `SHOW INDEXES [FROM t]` (session.cpp).
- **Optimizer**: `ChooseIndexes` (the fourth pass, `planner/optimizer.h` describes the rules) sets
  `ScanPlan::Access()`; the scan operator reads the found rows in ID order, or skips the row groups
  a zone map rules out, and always re-checks every filter. `OptimizeOptions{use_indexes}` and
  `Session::SetUseIndexes` turn it off for tests. `CastExactly` (`execution/cast.h`) converts a
  constant to the column's type or says it can't.
- **Constraints** (`engine/changes.cpp`): `TableChanges` holds only the changed rows; keys and
  references are found with `StoredWithKey` (an index whose first columns are the key's, else a
  scan).
- **Tests**: `tests/sql/indexes.test`; `tests/unit/index/` (model tests, keys, `IndexEquivalence`
  and `IndexFind`); catalog tests (reopening, layout round trip, a failed rewrite); the
  differential test now makes random indexes and runs every query with and without them.
  Mutation checks were run on the index paths and the checker (section 5's method).
- **Done when**: results match with and without indexes (80,000 SQLite-compared queries, both
  ways, and 60,000 targeted ones) and the model tests pass (B+tree: eight seeds of ~500,000
  operations per page size, found and fixed one real bug: a longer separator after rebalancing
  overflowed the parent).

### 7.8 Part 9 (transactions), done

The commits on `v2/part_9`, in order: the log, the page store and the transactional pager; the
transaction statements, connections and the server's per-client connections; the crash test.

- **Storage** (`docs/internals/storage.md`, "The write-ahead log"): `storage/wal.h` is the log
  file's format (a 48-byte header, frames of a 24-byte header plus a page, CRC-32C chained from
  frame to frame, a random salt per generation). `storage/page_store.h` is shared by every
  connection to a database: the index of each page's committed frames, snapshots (a version is a
  commit frame's number; numbers never repeat), the one writer (`BeginWrite` gives `kBusy`),
  `Publish` (sync, then make the frames visible), checkpoints at 1,000 frames
  (`DatabaseOptions::checkpoint_frames`), recovery in `Open`, and `OpenPath`'s flock plus a
  registry so the opens of one file in a process share a store. A failed commit sync stops the
  store (`Failure()`) until it is reopened.
- **Pager** (`storage/pager.h`): one connection's view. Its own buffer pool (`PageIo` interface;
  frames allocated when first used; `Discard`, `DirtyPages`, `Flush(id)`). Transactions begin by
  themselves at the first access (`Begin()` reports whether another connection committed since);
  the first change makes it the writer. Commit writes the dirty pages, re-logs pages a savepoint
  rolled back over (the "stale" ones), and the header if it changed; the last frame has the commit
  mark. Savepoints are an undo list (`Undo`: a page's bytes if it was dirty, else its frame).
- **Database**: a connection. `Begin/Commit/Rollback/Savepoint/RollbackTo/Release`, `Connect()`,
  `Reload()` (the whole catalog again, after a rollback that undid something or another
  connection's commit). The destructor commits, as Flush did; the Session rolls back first.
- **Session**: transaction statements at the top level only; autocommit per top-level statement;
  a savepoint per statement inside a transaction; TRY runs in a savepoint (`interpreter.cpp`).
- **Server**: each logged-in client gets `Connect()`'s connection; logins read the shared one
  after `Begin()`.
- **Tests**: `tests/sql/transactions.test` (with `connection NAME` lines, a new runner feature);
  `tests/unit/storage/pager_test.cpp` (crash, sync failure, retry, snapshots, the one writer,
  savepoints past the cache, and the transactional model test with faults and crashes);
  `tests/unit/engine/crash_recovery_test.cpp` (the done-when: every I/O point at
  `MAPSQL_TEST_SCALE=1000`, 100 points by default). `tests/support/fault_injecting_file.h` gained
  `FailEverything`, `CrashAfter` and `SharedFile` (keeps a file alive past the database).
- **Bindings, still to do**: Python's `commit()`/`rollback()` (and what `with` does), Go's
  `Begin`, helpers in C++, Rust and JavaScript. They need a C API function saying whether a
  transaction is open (`Session::InTransaction()`; the server would send it with each reply, so
  the protocol changes). Transactions already work through SQL in every binding.
- **Done when**: met. The workload's 26,456 I/O points all recover to the committed state.
- Decisions: pending review at the end of `statements.md` (semantics) and `storage.md` (format).

### 7.9 Part 10 (access control), done

One commit on `v2/part_10`. Everything is in the statements chapter ("Users, roles and
privileges"), with its decisions pending review at the end.

- **Catalog**: `mapsql_roles` (slot 8), `mapsql_role_members` (9), `mapsql_grants` (10:
  grantee, object, privilege, columns, grantable) and `mapsql_owners` (11: kind, name, owner);
  older files get them on open (`OpenSystemTable` in `database.cpp`). `Database` has
  `CreateRole`/`DropRole`/`GrantRole`/`RevokeRole`/`RolesOf`, `Grant`/`Revoke` (grants merge per
  grantee, object and privilege), `SetOwner`/`Owner`, `Allowed`/`AllowedSomewhere`, and the
  connection's user (`SetUser`, set by `Session::SetUser`). Drops and renames carry grants and
  owners (`ForgetObject`, `RenameObject`, `RenameGrantColumns` in `RewriteTable`).
- **Parser**: column lists after SELECT/INSERT/UPDATE/REFERENCES and `ON DATABASE`.
- **Checks**: `engine/privileges.h` walks a bound plan before it is optimized: each column
  reference is a read (except UPDATE/DELETE copying the target's own columns: `BoundQuery`'s
  `target_scan` and `written`), each scanned table needs SELECT somewhere, a view's projection
  (`ProjectPlan::View`) needs SELECT on the view and switches to the owner's rights. The session
  checks definitions by kind (`CheckDefinition`), records owners (`RecordOwner`), and checks new
  foreign keys' REFERENCES after CREATE/ALTER TABLE (`CheckNewReferences`); the interpreter checks
  expressions' subqueries and routine CREATE/DROP.
- **Tests**: `tests/sql/privileges.test` (a new `user NAME` runner line), and the done-when,
  `tests/unit/engine/privilege_matrix_test.cpp`, embedded and through a server. The C suite's and
  the server tests' `ada` now gets `GRANT CREATE ON DATABASE`; the example runner adds its user
  as a superuser.
- **Found on the way** (fixed on `v2/part_9`): a rollback that reloaded the catalog left a read
  snapshot open, so a connection's next statement could see stale rows.
- **Not yet**: `SHOW GRANTS`; role admin options; `SECURITY DEFINER` routines; ownership
  changes (`ALTER … OWNER TO`); column grants on views.

### 7.10 Part 11 (hardening and v2.0), done

The commits on `v2/part_11`: every decision accepted; the transaction helpers; the statement
fuzzer; the master benchmark and its performance fixes; the store-sharing fixes; fdatasync; the
example apps; the docs site; the release.

- **Transaction helpers**: `mapsql_in_transaction` (the server ends every reply after login with
  a status byte, `docs/internals/protocol.md`); Python's PEP 249 transactions (autocommit off,
  implicit `BEGIN`, `with` commits); Go's `BeginTx`; Rust's `Connection::transaction`; C++'s
  `Transaction` and `Database::Transaction`; JavaScript's `db.transaction(fn)`.
- **Performance** (found by `tests/bench/bench.cpp` with callgrind; `perf` needs root here):
  `ColumnPage::ReadColumn`/`ReadValue` read without decoding whole pages; `ParseCache` (64 parse
  trees per connection); `IsLive` skips the delete bitmap; the arena doesn't zero blocks; B+tree
  reads search pages in place and leaf inserts and erases change pages in place
  (`BTree::FindInLeaf`); `fdatasync` on Linux.
- **Fixed**: `PageStore::OpenPath`'s registry key (relative paths) and a close/open race.
- **Campaigns and results**: `docs/results/` (benchmarks, apps, testing). The campaign runner
  used was a throwaway script; the commands are on the testing page.
- **Example apps**: `examples/apps/` (five, `run_all.sh` rewrites their `RESULTS.md`).
- **Site**: `mkdocs.yml`, `docs/` (guides, a page per language embedding the tested shop programs
  with snippets, results, decisions, release notes); `tools/docs/build_site.sh`.
- **Release**: `tools/release/make_bundle.sh` makes the Linux bundle, the amalgamation zip and the
  examples zip; the GitHub release `v2.0.0` carries them.

### 7.11 Part 12 (closing the gap with SQLite), done

The plan and every decision are in `ROADMAP.md` (Part 12); the numbers in
`tests/bench/results-part12.md` and `docs/results/`. Where to look:

- **Kept plans**: `ParseCache::Entry::plan` (`client/connection.h`) holds a `PlanSlot`;
  `Session::RunKept` (`engine/session.cpp`) reuses a `KeptPlan` while `Database::SchemaVersion()`
  and the parameter types match. Parameters are `BoundParameter` slots; privileges are checked on
  every run. Operators that can start over say so (`PhysicalOperator::Reusable`).
- **Batches**: `mapsql_add_batch`/`mapsql_run_batch` (C API), `Session::ExecuteBatch`,
  `Connection::ExecuteBatch`; an `INSERT ... VALUES (?, ...)` takes every row in one run through
  the VALUES operator, anything else runs once per row; a plan that used a row's values (a NULL,
  `round(x, ?)`) is bound again for each row (`tests/unit/engine/batch_test.cpp`).
- **Scans and totals**: `TableStore::ReadRowGroupInto` writes straight into Vectors
  (`table/stored_field.h`); `TableStore::Totals` answers count, min, max and integer/DECIMAL sums
  for whole row groups (`AggregateOperator`, `tests/unit/engine/totals_test.cpp`);
  `TableStore::DeleteMany` deletes a batch with one bitmap write per row group.
- **B+tree**: `VisitRange` searches in place; the last leaf is remembered for in-order appends
  (`LastLeaf`), and in-order splits keep three quarters of a node.
- **Records and VACUUM**: `RecordVersion` (`storage/record.h`), kept per table in byte 13 of its
  root page; compact for new tables, wide for 2.0's until `VACUUM` (`Vacuum` in
  `engine/session.cpp`). VACUUM runs under `Pager::BeginCompacting`/`EndCompacting` (lowest free
  page first, then the free end of the file is cut off) and `Database::RewriteCatalog`; the
  checkpoint truncates the file (`PageStore::ShrinkTo`). The catalog is version 3; its own
  tables keep wide records so that 2.0 can still refuse the file cleanly.
  `tests/data/v2_0_0_shop.db` is a real 2.0.0 file (`tests/unit/engine/vacuum_test.cpp`).
- **Benchmarks**: `mapsql_bench --suite main|wide|timeseries`; the customer-load program used for
  the "millions of customers" numbers was a throwaway (ten columns, `id` primary key, one
  transaction or a commit per thousand), described in `tests/bench/results-part12.md`.
- **Left** (ROADMAP Part 12): batches in Go, Rust and JavaScript and in the protocol; group commit
  in the server; sorts, joins and aggregates that start over; faster lookups in tables much
  bigger than the cache (row-group directories are read page by page).

### 7.12 Part 13 (packages and platforms), done

The commits on `v2/part_13`, in order: packages from the amalgamation and batches in Go, Rust and
JavaScript; the release workflow; group commit and the Batch message; the site and docs. The
user's choices (2026-12-27): npm name `mapsql`, then `@once-1296/mapsql` when npm refused `mapsql` as too
close to `mssql`/`mysql`; all of Part 12's leftovers in scope; a release
workflow on a tag with PyPI through trusted publishing, and the first npm and crates.io uploads
by hand from their own accounts (never ask for their tokens); pushing `v2/part_13` for CI is fine.

- **Packages** (`docs/reference/bindings.md`, "Packages"): `tools/package/prepare.py` copies the
  amalgamation and the licence into `bindings/python/amalgamation/`, `bindings/node/amalgamation/`,
  `bindings/rust/mapsql-sys/amalgamation/` and, for Go, `bindings/go/mapsql_amalgamation.cpp` +
  `mapsql.h` (in the package's own folder: Go's build cache doesn't notice changes to files a
  `.cpp` includes from elsewhere). All ignored by git; the Go file is committed only on the
  release tag's commit (`go get` builds what the tag holds). It also checks that every manifest
  has CMakeLists.txt's version; `tools/release/set_version.py X.Y.Z` sets them all.
- **Python**: `bindings/python/pyproject.toml` (scikit-build-core; cibuildwheel settings); the
  package's CMakeLists.txt has a standalone branch that compiles the amalgamation into the module.
- **JavaScript**: `binding.gyp`, `addon-path.js` (MAPSQL_NODE_ADDON, ./mapsql.node from CMake,
  build/Release from node-gyp, prebuilds/<platform>-<arch>), `scripts/install.js` (keeps a
  prebuilt addon that loads, else node-gyp). Newer npm asks before running install scripts, and
  Bun and Deno don't run them: the prebuilt addons are what most users load.
- **Rust**: `mapsql-sys`'s default `bundled` feature (cc crate; sets MACOSX_DEPLOYMENT_TARGET to
  13.3 at least, for `std::to_chars`); MAPSQL_LIB_DIR overrides it. The in-tree tests use
  `--no-default-features --features mapsql/static`; cargo resolves the optional cc dependency
  anyway, so the builds no longer pass `--offline`. `cargo package`/`publish` need
  `--allow-dirty` (the generated files).
- **Go**: module `github.com/Once-1296/Custom_SQL_Journey/bindings/go/v2`, tags of the form
  `bindings/go/v2.2.0`; default build compiles the amalgamation (MinGW on Windows, C++ runtime
  linked statically); tags `mapsql_shared`/`mapsql_static` link a build.
- **CI**: `ci.yml`'s packages job (Linux, macOS, Windows) builds each package as users do and
  runs its binding's tests. `release.yml` builds bundles (manylinux_2_28 containers for Linux),
  wheels, the sdist, npm addons (five platforms) and the npm pack, the crates, a Go module check;
  on a `v*` tag it drafts the GitHub release and publishes to PyPI (environment `pypi`); npm and
  crates.io publish jobs run only once the repository variables NPM_TRUSTED_PUBLISHING /
  CRATES_TRUSTED_PUBLISHING are "true". While Part 13 was built it also ran on pushes to
  `v2/part_13` (building only); that trigger is gone. A run by hand (`workflow_dispatch`) needs
  the file on the default branch, which `main` doesn't have.
- **Batches**: Go `mapsql.Batch` (`CheckNamedValue` lets it through; `execBatch`), Rust
  `add_batch`/`run_batch`, JavaScript `runBatch` (addon `addBatch`/`runBatch`). `mapsql_reset`
  now drops a pending batch (it used to leave rows from a failed bind behind).
- **Protocol**: Batch message (type 8); Welcome ends with a u32 of features (`kFeatureBatch`);
  `RemoteConnection` sends batches in messages of `RemoteOptions::batch_message_bytes` (16 MiB),
  inside a savepoint when more than one, and falls back to a statement per row for an older
  server. `Server::Options::features` lets tests play an older server.
- **Group commit**: `PageStore::Publish(..., sync)`, `SyncLog()` (reports a lost sync once),
  `BeginRead(deferring)` (a non-deferring reader syncs first), checkpoints sync first, `LogSyncs()`
  counts syncs; `Pager::SetDeferSyncs`, `Database::SetGroupCommit`/`SyncCommits`;
  `Server::Serve` handles one request per connection, then up to two passes of sync + send.
  `Server::Options::group_commit` (default on); `ServerShared::group_commit` defaults off so
  only the real loop defers.
- **Benchmarks**: `tests/bench/server_bench.cpp` (`mapsql_server_bench`): commits by clients with
  and without group commit, SQLite with a thread per client, loading through a server;
  `docs/results/benchmark-server-2.2.0.json`.
- **Site**: `tools/docs/charts.py` makes HTML/CSS charts (log scales computed in Python, tooltips
  from `docs/javascripts/charts.js`, colours validated for colour-blind readers in both themes,
  a table of numbers under each); `<!-- chart NAME -->` on a page places one. New home page,
  theme colours and styles in `docs/stylesheets/extra.css`, a logo in `docs/assets/`.
- **Released 2026-12-27** as below. The tag's run published to PyPI (trusted publishing works)
  but its draft-release job failed (it downloaded the addon folders too; fixed on `v2/part_13`
  for the next release), so the draft release was made by hand from the run's artifacts. The
  user then published the release and made the first uploads to npm (`@once-1296/mapsql`, after
  npm refused `mapsql`) and crates.io; every registry was checked by a clean install. For the
  next release, trusted publishing can be set up on npm and crates.io and the repository
  variables turned on, so the workflow publishes all four.
- **How 2.2.0 was published** (ask before the next one): merge nothing into main;
  on `releases/v_2_2_0` commit the Go amalgamation (`git add -f bindings/go/mapsql_amalgamation.cpp
  bindings/go/mapsql.h bindings/go/LICENSE.md`), tag that commit `v2.2.0` and
  `bindings/go/v2.2.0`, push both tags; the workflow drafts the release and publishes to PyPI
  (after the user adds the pending publisher: project mapsql, repository
  Once-1296/Custom_SQL_Journey, workflow release.yml, environment pypi). The user then publishes
  the draft release, runs `npm publish once-1296-mapsql-2.2.0.tgz` (the workflow's npm artifact,
  repacked under the scoped name for 2.2.0) and
  `cargo publish --workspace --allow-dirty` (after prepare.py) themselves, and the site deploys
  with `tools/docs/build_site.sh deploy 2.2`.

What the brief said before the work, for the record:

- **PyPI**: the name `mapsql` is free (checked 2026-12-27). The binding is a C extension
  (`bindings/python/`) that CMake builds and stages into `build/*/bindings/python/stage`; there
  is no `pyproject.toml` yet. Wheels need one (scikit-build-core suits a CMake build), built per
  platform with cibuildwheel, with `libmapsql` bundled into each wheel (auditwheel on Linux,
  delocate on macOS) or linked statically from `libmapsql_core.a`.
- **npm**: `mapsql` was published by someone else and unpublished in January 2026; find out
  whether it can be claimed, or use a scope such as `@once-1296/mapsql` (the user decides). The
  addon is Node-API (`bindings/node/`), so one binary per platform serves every Node version;
  ship prebuilt binaries (prebuildify, or a package per platform as optional dependencies) so
  installing needs no compiler.
- **crates.io**: `mapsql` and `mapsql-sys` are free. `mapsql-sys` links the C library
  (`links = "mapsql"`); decide whether its build script compiles MapSQL from the amalgamation
  (`cc` crate; nothing to install first) or finds an installed `libmapsql`.
- **Go**: the module path is `github.com/Once-1296/Custom_SQL_Journey/bindings/go`. For `go get` of
  a 2.x version, Go wants the path to end in `/v2` and tags of the form `bindings/go/v2.1.0`; and
  cgo needs the C library, which the module could carry as the amalgamation so that `go get`
  builds it.
- **Windows bindings**: JavaScript, Go and Rust aren't built on Windows yet (section 6 says why);
  add them to CI's Windows job.
- **Bundles for more platforms**: `tools/release/make_bundle.sh` makes the Linux x86-64 bundle
  only; macOS (arm64) and Windows bundles could be CI jobs that upload their files.
- **Left from Part 12**, to offer the user as part of this or later: batches in the Go, Rust and
  JavaScript bindings and a batch message in the protocol (so a server runs a batch as one
  statement); group commit in the server.
- **The user's review**: Part 12's decisions (the ROADMAP's Part 12 table) were released with
  2.1.0 but not yet reviewed one by one; point the user at them, the compact-record and
  upgrade-on-open rows first.

CI note: the macOS job sometimes waits about fifteen minutes for a runner and is cancelled. That
is GitHub's capacity, not a failure: re-run the job (`gh run rerun <id> --failed`).

### 7.2 Known limits

- Correlated subqueries rebuild their operators for every outer row (and don't use indexes for the
  outer row's values yet); joins read their right side into memory; sort and aggregate
  materialize.
- No WITH RECURSIVE (an error says so), no updatable views, no DROP CONSTRAINT, no `DROP TABLE …
  CASCADE`; renaming a column a CHECK uses is refused.
- The differential test covers queries only; DML is specified by `tests/sql/` but not yet
  compared with SQLite. Extending the generator to INSERT/UPDATE/DELETE (comparing the resulting
  tables) would be a good first task after the review.
- A ctest quirk: `gtest_discover_tests` only re-lists tests when the test binary changes, so a new
  `.test` file shows up in ctest after the next rebuild (the binary itself always runs them all).

## 8. The user's engineering wish list, tracked

| Item | Status |
|---|---|
| Pratt parser | Done: `src/parser/parser.cpp` |
| Lexer lookahead | Done: `Peek(k)` in the lexer |
| Red-green tree | Done: `src/parser/syntax_tree.h` |
| LLVM-style RTTI | Done: `common/casting.h`; AST views, bound expressions and plan nodes use `classof` |
| Struct tagging | Done: `StrongId<Tag>` |
| Switch instead of if/else | Followed throughout |
| `.h` + `.cpp` | Followed throughout |
| Negative tests | Every error path has one |
| Cache testing | Buffer pool tests, including CLOCK behavior and fault injection |
| Delimiter-based CLI | Done: statements end at `;` as the lexer and parser see it |
| String interning | `common/interner.h` exists and is tested, **not yet used** (section 6) |
| CRTP for `unique_ptr` | **In use**: `BoundExprNode<Derived, Kind>` and `PlanNode<Derived, Kind>` supply `classof` and a `Clone()` returning `std::unique_ptr` (section 4.4). Physical operators can follow the same pattern. |

---

## 9. Reviews for the user

The user reviewed and accepted every decision of Parts 4 to 10 on 2026-12-26; they now sit in
each reference chapter's "Decisions" tables. Part 11 added a few more, without a separate review,
listed under "Made while adding the transaction helpers (Part 11)" in `docs/reference/bindings.md`
and in `docs/decisions.md`: point the user at those first. The tests written in Part 11 for them
to read: the transaction tests in each binding (`bindings/python/tests/`, `bindings/go/`,
`bindings/rust/mapsql/tests/api.rs`, `bindings/node/test/`, `tests/capi/capi_test.c`'s
`TestTransactions`), `DatabaseFileTest.OpeningAFileTwiceInAProcessGivesTwoConnectionsToIt`, and
the CRC-32C test's check of the table version.

## 10. What could come next

**The v2 roadmap is done** with Part 13 (section 7.12); **v3 is under way** (section v3). Further
candidates, beyond v3:

- **Single-row speed, further**: lookups in tables much bigger than the cache (row-group
  directories are read page by page), sorts, joins and aggregates that start over between runs.
- **Homebrew** and other package managers, beyond Part 13's PyPI, npm, crates.io and Go; musl
  (Alpine) wheels and addons; free-threaded CPython wheels.
- **A server on several threads**, so one long statement doesn't hold up every client (group
  commit already shares the syncs).
- From Part 6: cursors instead of whole results, IPv6, TLS, `mapsql mapsql://...` in the shell.
- From the security list (section 11): statement timeouts, a rate limit on handshakes, keyed
  hashing for hash indexes.
- The book: the user writes `documentation/` (never edit it; `documentation/README.md` is the
  one note Claude added, on request).

---

## 11. Security review

v3's own review (Part 10, findings 13-23: the time limit, Windows' `SO_EXCLUSIVEADDRUSE`, the
unseeded hash, and what was reviewed) is in v3.8h's table. Below is v2's.

Found while building Parts 6 and 7. On 2026-12-25 the user asked for 1 to 7 to be fixed, and the
rest where they matter; they chose in-house Noise-style encryption for 1 and a superuser flag for
3. Severity is for a server reachable from a network. Status as of the commits on `v2/part_7`:

| # | Issue | Severity | Status |
|---|---|---|---|
| 1 | Traffic was unencrypted | High | **Fixed** (`fcd5df8a`, `9e355e82`): protocol 2 is Noise_NX_25519_ChaChaPoly_SHA256 (`net/noise.h`, `net/secure_channel.h`), SCRAM signs the handshake hash, clients can pin `?server_key=` |
| 2 | Listened on 0.0.0.0 by default | Medium | **Fixed**: the default is 127.0.0.1 |
| 3 | Any user could change or drop every user | High | **Fixed** (`899646ac`): only superusers manage users; table privileges are still Part 10 |
| 4 | Memory exhaustion before login | High | **Fixed** (`9e355e82`): 64 KiB frames before login, refused from the header |
| 5 | One stalled client stalled everyone | High | **Fixed** (`9e355e82`): non-blocking sockets, `server/server_connection.h` per connection |
| 6 | No limit on logins or connections | Medium | **Fixed** (`9e355e82`): `ServerLimits`, `LoginThrottle` |
| 7 | Files were created world-readable | Medium | **Fixed**: new files are 0600 (POSIX); `mapsqld` warns about a file others can reach |
| 8 | Unknown users' salts changed on restart; a skipped HMAC | Low | **Fixed** (`9e355e82`): `login_secret` in `mapsql_settings`, made-up keys checked like real ones |
| 9 | Passwords in SQL text reach shell history | Low | **Documented** (server chapter, "Passwords in SQL"); `mapsqld --add-user` is the way |
| 10 | Protocol and server weren't fuzzed | Medium | **Fixed**: `mapsql_server_fuzzer` (four modes, through the real handshake and login). Its first minutes found a result payload whose row count made a client run out of memory (fixed: counts are checked against the bytes left); then 88,000 inputs ran clean under ASan |
| 11 | Bindings cut values over 2 GiB (Rust could read past a string) | Low | **Fixed**: every binding refuses them with a DataError |
| 12 | Embedded mode has no authentication | By design | **Documented** (server chapter, "Keeping the file safe") |

Still open, to keep in mind:

- **A long statement holds up the whole server**, logged-in users only (an endless `WHILE` is
  one). Part 9's concurrency helps readers; a statement timeout or interrupt would be the fix.
- **X25519 costs about 0.4 ms**, three per handshake: a flood of handshakes costs the server CPU
  even within the connection limits. A per-address rate of new connections would bound it.
- **Without a pinned key**, a fake server collects a proof it can guess the password from
  offline (as with TLS without certificate checks). Pinning is optional by design.
- `mapsql_column_bytes` returns `int`: a value over 2 GiB made inside the database (by SQL
  string functions) would be misread by the bindings.
- The crypto is MapSQL's own, checked against RFC vectors, another Noise implementation and
  OpenSSL (1,000 random cases), but not audited. Part 11's fuzzing should keep running the
  server fuzzer (copy it out of this checkout first: libFuzzer's `-jobs` can't run a binary from
  a path with a space).
- Hash indexes hash with FNV-1a from a per-index random seed: fine against accidents, but not a
  keyed PRF like SipHash, so someone who could learn the seed (it's in the file) could make keys
  collide and slow that index down.
- All of these have run in CI since Part 9, on Windows too.

## 12. Memory and the tracker page

A private tracker page made for the user, "MapSQL Security Fixes"
(https://claude.ai/artifact/3mBeRr4QKCkDDSxizSvvJR), shows the security list and the plan through
the 2.0.0 release. Its rows live in the page's store: `data/tracker/issues` (one per security issue: n,
issue, severity, status, fix, commits) and `data/tracker/plan` (step, status, detail). Update the
plan's rows with the ArtifactData tool as parts land (read a row first to get its version).

The agent memory for this project
(`~/.claude/projects/-home-archuserbtw-Github-Projects-Custom-SQL-Journey/memory/`) holds the
goals, the user profile, the work split, the `documentation/` rule and the current status. It is
loaded automatically, but this file is the complete reference: if they ever disagree, trust the
repository and ask the user.

---

## Prompt for the next session

Paste this to resume (written 2027-01-01 after the 3.0.0 release):

```
Resume MapSQL after the 3.0.0 release: v4.0 planning. Read plans/v4.0.md first (everything v3
left open, with the measurements, the decisions each workstream needs from me, and a possible
order), then HANDOFF.md section v3.8i (how 3.0.0 was finished and released), v3.0 (the goals,
which carry over), v3.3 (how a gate works) and v3.10 (lessons), then sections 1, 5 and 11.

Branches: work from v3/part_10 (this file is there and on releases/v_3_0_0); main is the cleaned
3.0.0 (no handoff, roadmap or dashboard) and only changes at a release. Start v4 on a branch
v4/part_1 from v3/part_10.

First, with no code changes: check that 3.0.0 is installable from every registry (pip install
mapsql==3.0.0, npm install @once-1296/mapsql@3.0.0, cargo add mapsql@3.0.0, go get
.../bindings/go/v3@v3.0.0) and that CI on main is green. Then propose a v4.0 plan from
plans/v4.0.md for my review: the parts in order, what each changes (file format, protocol, API),
the decisions for me (section 2.3 and the others), the datasets and disk needed (the test bench
partition has 124 GB), and how each part is gated. Don't build anything before I accept it.
Never edit documentation/; never open PRs; ask before pushing anything new.
```
