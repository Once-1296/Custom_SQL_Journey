<!-- Read CONTRIBUTING.md first. A pull request needs a `confirmed` or `accepted` issue,
     except for typos and small documentation fixes. -->

Closes #

## What changes

<!-- One logical change. What it does and why this way. -->

## Kind

- [ ] Bug fix
- [ ] Performance
- [ ] Feature
- [ ] Documentation only

## Evidence

<!-- Fill in the part for your kind; delete the others. -->

**Bug fix**: the test that fails without the fix: `path/to/test`, and how I checked that it fails
without it:

**Performance**: before and after on the same machine, release build:

| Workload | Before | After | Change |
|---|---:|---:|---:|
|  |  |  |  |

- Instructions per operation (`tools/perf/instructions.py`): ...
- Wall clock (`tools/perf/bench_stages.sh`, interleaved, best of 2 or more rounds): ...
- No workload above +3% instructions (`tools/perf/ci14/run.sh check HEAD`, or CI's job): yes / no

**Feature**: tests added, docs page updated, release-notes line, compatibility (old files still
open, bindings unchanged or updated):

## Checklist

- [ ] `tools/verify.sh` passes (formatting, dev, asan, asan-clang, release)
- [ ] New behaviour has tests, including a negative test for each error path
- [ ] Docs (`docs/`) and `docs/release-notes.md` updated if users see the change
- [ ] No change to the file format or the wire protocol, or the issue accepted it
