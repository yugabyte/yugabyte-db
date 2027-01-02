# Review conventions for src/yb

These apply to C++ changes under `src/yb/` in addition to the repo-root [REVIEW.md](../../REVIEW.md). `lint.sh` enforces none of them. Report each at **MEDIUM** when a PR adds or edits the construct; do not flag pre-existing code the PR merely touches. Skip this file for backport PRs.

Flag new code that departs from the C++ rules in the [coding style guide](../../docs/content/stable/contribute/core-database/coding-style.md), including the legacy forms in its "Preferred utilities" table, and cite the section.

## Errors and logging

`CHECK` or `assert` on a fallible path is a crash: use `RETURN_NOT_OK`, `VERIFY_RESULT`, `RSTATUS_DCHECK`, or `SCHECK` (coding style: "Error checking macros"). An impossible state that is not worth crashing release builds for is `LOG(DFATAL)`. A `Status` that is computed and dropped, or an error path that logs and continues where it should return, is a finding.

In log messages, `Status` messages and `ToString`, binary data in a `std::string`, `std::string_view` or `Slice` is printed as hex, with `AsDebugHexString` or `Slice::ToDebugHexString`. `Slice::ToDebugString` is also acceptable, since it escapes non-printable bytes. When it is known to be an encoded `DocKey` or `SubDocKey`, it is printed with `DocKey::DebugSliceToString` or `SubDocKey::DebugSliceToString` instead. `AsString` and `Format` print all three as raw bytes, also when nested in a pair, a collection or a struct printed with `YB_STRUCT_TO_STRING`. `<<` is fine only for a `Slice`. For a collection, pass `AsString` a transform that formats each element.

## Tests

- No fixed sleeps as synchronization: `WaitFor` on the condition, or a sync point.
- `ASSERT_*` over `EXPECT_*` when the rest of the test depends on the check.
- `ASSERT_OK` and `EXPECT_OK` are do/while macros and accept no `<<` streaming; a suggestion to add one is itself a bug.
- Prefer `MiniCluster` to `ExternalMiniCluster` unless the test needs separate processes.
- Test-only flags and functions carry the `TEST_` prefix, and a delay flag treats 0 as "off".
- A gflag a test sets and never restores is not a finding in a `YBTest` fixture: its `google::FlagSaver` (`src/yb/util/test_util.h`) restores every gflag after each test, so later tests in the same process do not see the value. Flag it only when setting the flag ran its `REGISTER_CALLBACK`, which the restore does not rerun, or when the variable is a plain global rather than a gflag.

## Concurrency

- Mutex-guarded members carry `GUARDED_BY`; a new `NO_THREAD_SAFETY_ANALYSIS` needs a stated reason.
- Callbacks, blocking work, and significant allocations (large buffers, or ones proportional to the data) should not run while a lock is held. A small fixed allocation under a lock is fine.
- Ask who guarantees an object outlives an async continuation that captures it.

## Raft operations

An index alone identifies only a committed operation: an uncommitted one can be replaced by another with the same index. Code that handles operations that may be uncommitted uses `OpId`, or says in a comment why the index is enough.

## Hot paths

On a path that runs per request, per row or per applied operation, flag a new mutex acquisition (also inside a getter), a clock read, an allocation that is released right away, a copy or decode of an encoded value that could be compared or referenced as is, and work that only a rare case needs. Say who calls the code and how often. Without that it is not a finding.

## Flags

- A flag that is read only at startup is declared with `DEFINE_NON_RUNTIME_*`. When a flag is read as each object is created, its description says that a change at runtime affects only new objects.
- A size that depends on the machine, such as a shard count, is a flag whose default means the computed value: 0, or -1 when 0 is a valid size.
