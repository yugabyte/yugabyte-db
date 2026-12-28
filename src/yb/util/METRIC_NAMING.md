# Metric naming standard

**A metric name says what is measured. Anything that varies goes in a label.**

If part of a metric name is a *value* (an RPC method, statement type, thread pool, task type,
table, command, enum number, server type...), it belongs in a label.

```
BAD:  service_request_bytes_yb_tserver_TabletServerService_Write
GOOD: service_request_bytes{server_type="yb_tserver", service_type="TabletServerService", service_method="Write"}
```

## The one-question test

> Does this token name **a value of a shared dimension** (-> label) or **a different quantity**
> (-> a separate metric)?

| Names | Verdict |
|---|---|
| `threads_started_acceptor` vs `threads_started_rpc_worker` | same quantity, different pool -> **label** |
| `ybp_health_check_master_down` vs `ybp_health_check_tserver_down` | same check, different server -> **label** |
| `rocksdb_block_cache_add` vs `rocksdb_block_cache_add_failures` | different quantities -> **separate metrics** |

## Scope: hand-written names, for now

The rules cover names a person writes: a metric you define, and new code that builds names (a
`Format()` call, a macro, a generator). They don't cover the names that existing generators stamp,
because the author of the change can't fix those without changing the generator, and that renames
every metric it already emits.

| Adding one of these | adds these names | built in |
|---|---|---|
| RPC | 5: `service_{request,response}_bytes_*`, `proxy_{request,response}_bytes_*`, `handler_latency_*` | `gen_yrpc` |
| RPC service | `rpcs_in_queue_*` | `rpc/service_pool.cc` |
| Thread category | `threads_started_*`, `threads_running_*` | `util/thread.cc` |
| Mem tracker | `mem_tracker_<path>`; each CDC stream adds one with the stream ID in its name | `util/mem_tracker.cc` |
| Master async task type | `*_Task`, `*_Attempt` | `master/master.cc` |
| Sys catalog entry type | `num_entries_with_type_*_loaded`, `duration_ms_loading_entries_with_type_*` | `master/sys_catalog.cc` |
| YCQL system table | `ycql_queries_*` | `master/yql_virtual_table.cc` |
| Call to a metrics macro | one per metric in the macro | `THREAD_POOL_METRICS_DEFINE`, `ROCKSDB_TASK_METRICS_DEFINE`, the Redis macros |

These are known debt, and the RPC byte counters and CDC mem trackers in this table are the two
largest costs we measured. Once a generator puts its values in labels, its row goes away.

## Why

- **Some backends pay per name.** OpenObserve keeps one stream per metric name with hourly
  partitions, so many names means many small Parquet files. Collapsing a few name-encoded families
  in a test environment took 3,023 -> 1,458 streams. This point doesn't apply to Prometheus or
  Thanos: they store one series per distinct label set, and the name is just another label. The
  points below apply to every backend.
- **Refactors rename metrics.** Perf Advisor lists three historical names for one memtable gauge
  because each mem-tracker refactor renamed the metric.
- **Every consumer ends up regex-parsing `__name__`**, e.g. YBA's
  `handler_latency_(yb_[^_]*)_([^_]*)_([^_]*)(.*)`, which mis-parses `yb_stateful_service`.
- **You can't aggregate across the dimension** (`sum by (service_method)`) without that regex.

Labels don't make a query immune to change. If an RPC moves to another service, its `service_type`
label changes, and a query that selects the old `service_type` returns nothing, just as one that
selects the old name does. Only queries that leave `service_type` out keep working.

## Rules

The review guides ([src/yb](../REVIEW.md#metric-names),
[managed](../../../managed/REVIEW.md#metric-names)) refer to these by ID and say which ones block a
PR.

- **MN1: static names.** The name is a string literal. Don't build it with
  `Format()`/`+`/`Sprintf`/f-strings or token pasting, and don't add code generation that stamps one
  metric per method, command or statement.
- **MN2: no values in names.** No enum numbers, statement or task types, pools, server types,
  tracker paths or IDs.
- **MN3: the value goes in a label**, through whichever mechanism the exporter has (see below).
- **MN4: one YBA enum constant per quantity.** `PlatformMetrics` derives the name from the constant,
  so a constant per server type, check or task is a value in the name.
- **MN5: honest prefix.** A count doesn't belong under `handler_latency_`.
- **MN6: cardinality.** Bounded values (method, pool, op, check) are fine as labels. For unbounded
  ones (table, tablet, user, query), say in the PR why the metric needs that dimension at all.
- **MN7: no hand-added `_sum`/`_count`/`_total`.** YB histograms emit `_sum`/`_count`; some
  pipelines append `_total`.
- **MN8: a rename is a breaking change.** It breaks YBA, YBM, Perf Advisor and customer dashboards
  and alerts. The PR lists the old and new names, the consumers checked and how they move over, for
  example by emitting both names for a while, as `ybc_pg_webserver_wrapper.cc` does for
  `CatalogCacheMisses`. **Folding a family into labels is also a rename**, of every metric in the
  family at once. Do it as a planned migration, not as a side effect of another change.

## How to do it right

**C++ servers.** Labels come from `MetricEntity` attributes. Define an entity type for the
dimension and instantiate the same prototype on one entity per value. A new entity type also
needs a branch in `MetricEntity::ReconstructPrometheusAttributesUnlocked`
(`metric_entity.cc`) that exports its attributes; without one its metrics never reach
`/prometheus-metrics`. Precedents: `METRIC_ENTITY_cgroup` (`tserver_cgroup_manager.cc`) and
table/tablet entities.

```cpp
METRIC_DEFINE_entity(thread_pool);   // + an allowlist branch in MetricEntity's Prometheus attributes
METRIC_DEFINE_gauge_uint64(thread_pool, threads_started_by_pool, "Threads started", ...);

auto e = METRIC_ENTITY_thread_pool.Instantiate(registry, "thread_pool." + pool,
                                               {{"thread_pool", pool}});
METRIC_threads_started_by_pool.InstantiateFunctionGauge(e, ...);
```

**YSQL exporter.** It has no `MetricEntity`; it passes the label map to `PrometheusWriter` itself.
Copy how `DbCatalogCacheMetricPrometheusVisitor` (`ybc_pg_webserver_wrapper.cc`) sets `db_oid` and
`table_name`, but not the `_count` it appends to the name.

**Go (client_golang).** Use `Namespace`/`Subsystem` for prefixes and `*Vec` for values.

```go
BAD:  prometheus.GaugeOpts{Name: fmt.Sprintf("%s_queue_size", pool)}
GOOD: prometheus.NewGaugeVec(prometheus.GaugeOpts{Namespace: "billing", Name: "queue_size"}, []string{"pool"})
```

**Java (io.prometheus / Micrometer).**

```java
BAD:  Gauge.builder().name("ts_universe_" + type + "_status")
GOOD: Gauge.builder().name("ts_universe_status").labelNames("universe_type")
```

**Python (prometheus_client).**

```python
BAD:  Gauge(f"ybm_{job}_duration_seconds", "...")
GOOD: Gauge("ybm_job_duration_seconds", "...", labelnames=["job"])
```

**Queries.** Select on labels, not on `__name__` regexes:
`rpcs_in_queue{service_type=~"Master.*"}`, not `{__name__=~"rpcs_in_queue_yb_master_.*"}`.

## The CI gate (`metric-name-lint`)

The gate is advisory: the check is not required, and `pr-lint` shows its findings as warnings.

- **A PR fails only for files it changes.** The whole repo is scanned, so that families spread over
  several files are found, but a finding in a file the PR doesn't touch is only listed. A PR that
  changes the checker or `.metric-name-lint.json` is judged on the whole repo.
- **Existing debt is in the baseline file, which can only shrink.**
  - Fixed an old one? CI fails until you run `metric_name_lint.py --update-baseline` (a full
    scan; it refuses `--files`) and commit the smaller baseline.
  - A PR that *adds* baseline entries for files it changes, or changes the gate settings in
    `.metric-name-lint.json`, fails unless it carries the `metric-naming-exception` label.
    Today anyone who can label PRs can apply it, so reviewers must check that the PR explains
    the exception. Restricting it (a CODEOWNERS entry for the baseline file) is a follow-up.
- **One-off exception:** add
  `// metric-name-lint: allow(<why, and the migration issue>)` on the line or the line above.
  A non-blank reason is required.
- **Queries that regex-match `__name__`** are reported as warnings. They never fail the check
  and never count as baseline growth.
- **Run it locally** with `python3 build-support/metric_name_lint.py`, or add
  `--files <changed files>` to check only those files.

### What it doesn't catch

The checker reads source, so it sees a name only where code spells it out: a `METRIC_DEFINE_*` with
the name in it, or a name formatted or concatenated inline or in a local variable just before use.

- **Names from existing generators.** A new RPC, macro call or mem tracker adds names with no
  finding: the baseline records the code that builds the names, not each name it builds. So a clean
  check doesn't mean that a PR adds no name-encoded metrics.
- **Members of a family are tracked one by one only when each is written out**, like
  `handler_latency_yb_cqlserver_SQLProcessor_*`. Adding one of those is a new finding.
- **Names built further away** (helpers, config) are left to review.

A nightly job scrapes `/prometheus-metrics` on a live single-node cluster (`--scrape`) and lists
families that share a prefix. It sees generated RPC names, but not names that need a workload the
cluster doesn't have, such as a CDC stream's mem tracker.
