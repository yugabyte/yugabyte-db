# Review conventions for src/yb

These apply to C++ changes under `src/yb/` in addition to the repo-root [REVIEW.md](../../REVIEW.md). `lint.sh` enforces none of them, though it warns about some [metric names](#metric-names). Unless a section says otherwise, report each at **MEDIUM** when a PR adds or edits the construct; do not flag pre-existing code the PR merely touches. Skip this file for backport PRs.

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

## Metric names

Check added and renamed metrics against rules MN1-MN8 in [METRIC_NAMING.md](util/METRIC_NAMING.md). These are not naming-style nits: a value in a metric name makes every consumer parse `__name__`, and taking it out later breaks dashboards. Report them at **HIGH**; they block the PR.

Block a name the PR writes by hand:

- **MN1:** a new metric whose name is built from a variable (`Format()`, `+`, token pasting), or a new macro or generator that stamps one metric per value.
- **MN2:** a new metric with a value in its name, including a new member of a hand-written family (`handler_latency_yb_cqlserver_SQLProcessor_*`), or two or more new names that differ only by a value.
- **MN3:** a new entity type with no branch in `MetricEntity::ReconstructPrometheusAttributesUnlocked` (`util/metric_entity.cc`), since its metrics never reach `/prometheus-metrics`. The rule asks for a label, not for a `MetricEntity`: labels passed to `PrometheusWriter` directly, as the YSQL catalog-cache metrics do, are fine.
- **MN5, MN7:** a count under `handler_latency_`, or a hand-added `_sum`, `_count` or `_total`.
- **MN6:** a label with unbounded values (table, tablet, user, query) that the PR description doesn't justify.
- **MN8:** an existing metric is renamed, and the PR description doesn't list the old and new names, the consumers checked (YBA, YBM, Perf Advisor) and how they move over. Folding a family into labels counts: it renames every metric in the family. Don't ask for a fold in a PR that isn't already renaming those metrics.

Don't block:

- **Names an existing generator stamps** for a new RPC, service, thread category, mem tracker, task type or macro call ([full list](util/METRIC_NAMING.md#scope-hand-written-names-for-now)). The author can't follow the rules there until the generator is changed.
- Changes to existing name-encoded metrics that add no new name.
- A `metric-name-lint: allow(<reason>)` suppression whose reason names the migration issue. Do flag a new entry in `build-support/metric_name_lint_baseline.json`.
