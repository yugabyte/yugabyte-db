# Costing parallel worker launch in YSQL

## Introduction

Launching a parallel worker costs far more in YugabyteDB than in PostgreSQL,
and the cost grows with the number of relations the worker's plan opens. A
PostgreSQL worker forks from the postmaster, attaches to shared memory and
reads catalog data from local files that the leader has usually warmed in
shared buffers. A YSQL worker also initializes pggate and starts with empty
catalog caches, and the YSQL catalog lives in the master's sys catalog tablet,
so every relcache entry the worker builds is a burst of catalog reads.

Upstream models worker launch as one `parallel_setup_cost` per Gather. The
measurements below find three delays that a flat charge cannot follow: one per
relation in the worker's plan, one per worker, and one per worker per relation.
The model charges the first. On the three-node cluster measured below, the
600-partition `count(*)` of #36424 ran 15 times slower as a 2-worker Parallel
Append than as the serial plan. That query shows the delay and not what the
charge does to plan choice, because its plan costs carry a second error (What
the measurements establish).

Catalog preloading replaces the per-relation delay with a fixed delay several
times larger, which follows the catalog of the database and not the plan. The
model charges it from the catalog rows that the planning backend preloaded.
Without that charge the planner picks a 2-worker plan for the one-table LIMIT
query of #36851, and on the single-node cluster measured below, with
preloading on, launching the two workers took 131 ms against 106 ms for the
whole serial plan.

This document records what the model charges, the measurements behind the
charge, where the model departs from the measurements, and how to redo them.

## The model

Both `cost_gather()` and `cost_gather_merge()` in
`src/postgres/src/backend/optimizer/path/costsize.c` charge:

```
startup_cost += parallel_setup_cost
             +  yb_parallel_setup_cost_per_relation * relations
```

`parallel_setup_cost` is upstream's GUC with a YB default of 4080
(`YB_DEFAULT_PARALLEL_SETUP_COST`). `yb_parallel_setup_cost_per_relation` is a
YB GUC with a default of 60 (`YB_DEFAULT_PARALLEL_SETUP_COST_PER_RELATION`),
which is three catalog reads at the default `yb_local_roundtrip_cost` of 20.
Both defaults are in `src/postgres/src/include/optimizer/cost.h`.

`relations` is the number of tables and indexes scanned under the Gather,
counted by `yb_count_scan_relations()` on the Gather's subpath:

- A Seq Scan counts one relation, the table. An Index Scan or Index Only Scan
  counts two, the table and the index, whichever index it is. A bitmap scan
  counts the table and one for each index scan under it. A TID scan and a scan
  of a foreign table count one.
- An Append or Merge Append counts the sum of its children, so a partitioned
  table counts once for each partition left after plan-time pruning.
- A join counts both of its inputs.
- An aggregate, grouping sets, group, sort, incremental sort, limit, material,
  memoize, projection, project set, unique or subquery scan path counts what
  its input counts. A `min()` or `max()` that the planner turned into index
  scans counts those scans.
- A scan of anything else, such as a function or a VALUES list, counts
  nothing.
- A window aggregate and an INTERSECT or EXCEPT are not in the count, because
  the planner never puts one below a Gather: a window function is parallel
  restricted, and the result of an INTERSECT or EXCEPT is not marked parallel
  safe.
- The count is by scan: a table or an index that the plan scans twice counts
  twice (Limits).

Where a new backend preloads its catalog caches
(`YbCatalogPreloadRequired()`), a worker repeats the preload and the relations
of its plan are in its caches by then. A preload term is charged, and the
per-relation term only under a minimal preload:

```
startup_cost += parallel_setup_cost
             +  (4200 + 0.77 * db_relations + 0.22 * db_attributes
                 + 0.18 * db_statistics + 0.002 * proc_names^2 / 2)
                * yb_parallel_setup_cost_per_relation / 60
```

- The four counts are the rows that the planning backend's own preload put in
  its catalog caches: the rows of `pg_class`, `pg_attribute` and
  `pg_statistic`, and the distinct function names of `pg_proc`.
  `YbPreloadCatalogCache()` records them. `YbGetCatalogCachePreloadedRows()`
  returns the three row counts and `YbGetCatalogCachePreloadedLists()` the
  number of function names. A table that the preload settings leave out counts
  nothing, so the terms follow the gflags without reading them.
- The function names enter squared because the preload of `pg_proc` compares
  each row's name with the names before it (Catalog preloading).
- The charge uses counts and not the time the backend's preload took. A count
  depends only on what the catalog held at the preload, so a worker that
  preloads the same catalog loads as much. The time depends on the backend as
  well: on the laptop on 2026-11-18 a client backend preloaded in 213 to 265
  ms and a worker in 62 to 71 ms, and a client backend's time differed from
  one connection to the next.
- The constants are in `cost.h` (`YB_PARALLEL_PRELOAD_COST_*`). They scale
  with `yb_parallel_setup_cost_per_relation`, so setting it to 0 removes the
  whole charge in either case.
- A minimal preload (`YbUseMinimalCatalogCachesPreload()`) leaves user
  relations out, so both the preload term and the per-relation term apply.

Neither charge depends on the worker count. The workers prime their caches
concurrently, so the delay before the first tuple grows less than in proportion
to the worker count, and the part that does grow with the worker count is not
charged (Where the model departs from the measurements).

Setting `yb_parallel_setup_cost_per_relation` to 0 removes the charge. A test
that sets `parallel_setup_cost` to 0 to force a parallel plan sets this GUC to
0 as well where the charge would otherwise change the test's plans. Because
the charge is fixed for a given plan,
a binary without the GUC reproduces it for a plan with a single Gather by
setting `parallel_setup_cost` to `4080 + 60 * relations`.

The cost is charged in `startup_cost` because startup cost is neither divided
by the parallel divisor nor reduced by LIMIT interpolation, and a rescan
charges it again: the default branch of `cost_rescan()` returns the path's
startup cost as the rescan startup cost. That matches the executor, where
every rescan of a Gather shuts its workers down and launches new ones.

## Why a worker pays per relation

A parallel worker is a new backend, so its relcache is empty. Before its first
fetch the worker initializes every scan node in its copy of the plan, and
opening a relation builds a relcache entry from catalog rows the worker has to
read. `EXPLAIN (ANALYZE, DIST)` reports these as Catalog Read Requests.

In the measurements below, a worker made three catalog reads for each table
and three for each index its plan opened. For an index scan on the primary key
of each of R partitions that was 22 + 6 R reads: six for each partition with
its primary key, and 22 that do not depend on R. A plan of one table and one
index made 25 to 30 depending on the query, and a scan through a secondary
index made the same 27 as a scan through the primary key.

`yb.orig.parallel_launch_estimate` in the planner estimates schedule checks
the counts against the charge. In its harness, on the laptop on 2026-11-19:

- A Seq Scan of each of R partitions made 16 + 3 R reads, and an Index Scan by
  the primary key or by a secondary index, an Index Only Scan, and a hash join
  of the partitions with a table each added six for each partition.
- Unique, covering, expression and partial indexes read the same as a plain
  index, and non-colocated, hash-partitioned and 42-column tables the same as
  a plain table.
- A table with a column default, a check constraint, a generated column, a
  foreign key, a trigger or a row security policy took one more read for each
  table, four in all. In queries of one table, the first table of such a kind
  also added reads that a second table did not: 2 for a trigger or a foreign
  key, and about 10 for a generated column, a policy, or a default with a
  check constraint.
- A worker reads the catalog only for the partitions left after pruning at
  executor startup, five reads for each under an Index Scan.

The merge of PostgreSQL 19 (`0aa2b9d4187374add8b5a461c2fcbf68a13a3c4d`) added
a read. PostgreSQL keeps NOT NULL constraints in `pg_constraint` since version
18, and the relcache entry of a table with a NOT NULL column reads them. A
primary key column is NOT NULL, so every table with a primary key takes the
read. In the same harness on 2026-12-08:

- A table with a NOT NULL column made four reads, and a table with no such
  column three, as an index did.
- A column default, a generated column, a foreign key, a trigger or a row
  security policy took a fifth read. A check constraint added none: its row
  comes with the read of the NOT NULL constraints.
- A partition left after pruning at executor startup made six reads under an
  Index Scan, one fewer than a partition left after plan-time pruning. Before
  the merge the two were five and six. Which read the worker saves was not
  traced.

On 2026-12-16 the test gained scans that a worker runs whole, without a
parallel variant. A YB Bitmap Table Scan by a secondary index made the reads
of an Index Scan by that index. So did the Index Scans of a subquery below
the Gather, under grouping sets and under a `min()` that the planner turned
into index scans. From one partition to two, the `min()` plan added one read
more than the partition's seven, and the plan over two or more partitions has
a Merge Append where the plan over one has none.

The measurements below were not repeated after the merge, and the default
still prices three reads for every table (Limits).

A worker opens every relation under a Parallel Append even though it scans only
a share of them: the count per worker is the same at every worker count from 1
to 12. The leader's cache is warm after the first execution in a session, so a
serial plan makes no catalog reads.

## Measurements

Taken 2026-11-13 in three environments:

| environment | nodes | hardware | build |
| --- | --- | --- | --- |
| three-node | 3, RF3, one AWS availability zone | m6i.4xlarge (16 vCPU), AlmaLinux 9.5 | `11848c2452a46160d47da9f8f40d4f757ce398fd` |
| single-node | 1, RF1, same zone | m6i.4xlarge | `11848c2452a46160d47da9f8f40d4f757ce398fd` |
| laptop | 1, RF1 | Apple M5 Pro (18 cores), macOS 26.7 | `01462d4e3d10038a2d6f69099f9531e832a54365` |

Both builds are master without this change, and the first build is the second
plus 14 commits that touch neither the planner nor worker startup. The two AWS
clusters ran with TLS on for node-to-node and client-to-node traffic and
`pg_client_use_shared_memory=true`. The laptop ran without TLS and with
`pg_client_use_shared_memory=false`. `max_worker_processes` and
`max_parallel_workers` were raised to 32 everywhere, because at the default of
8 a sweep past 8 workers silently launches fewer workers than planned. The
catalog preload gflags were at their defaults for the first pass.

Method: a colocated database holding `pt600`, a table range-partitioned on its
primary key into 600 partitions of 100 rows, analyzed. The query is
`select count(*) from pt600 where k < N`, with N chosen so that plan-time
pruning leaves 1, 10, 50, 100, 200, 400 or 600 partitions. Under
`yb_test_force_parallel = force` and `max_parallel_workers_per_gather = w` the
plan is a Gather with exactly w workers over a Parallel Append of one Parallel
Index Scan per partition, with the aggregate pushed down. Each cell is
`EXPLAIN (ANALYZE, DIST, SUMMARY ON, FORMAT JSON)` run eight times in one
session, so the leader's cache stays warm, and the median of the last six.
Worker counts were 0 (serial), 1, 2, 4, 8 and 12. The coefficient of variation
was under 12% in every cell on the three-node cluster and under 3% in most.

Execution time in milliseconds on the three-node cluster, from a node that does
not host the master leader:

In these tables a relation is a partition scanned through its primary key,
which the model counts as two relations.

| relations | serial | 1 | 2 | 4 | 8 | 12 |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 0.3 | 29.2 | 29.8 | 31.4 | 38.0 | 49.5 |
| 10 | 1.5 | 46.4 | 48.2 | 52.5 | 60.8 | 71.0 |
| 50 | 7.1 | 129.4 | 131.9 | 143.3 | 167.3 | 186.6 |
| 100 | 14.9 | 229.2 | 241.4 | 259.0 | 297.4 | 335.9 |
| 200 | 28.4 | 439.7 | 451.5 | 489.7 | 562.2 | 626.4 |
| 400 | 62.6 | 852.8 | 872.5 | 956.9 | 1097.3 | 1222.1 |
| 600 | 92.2 | 1273.3 | 1313.1 | 1435.2 | 1643.2 | 1817.6 |

A least-squares fit of the parallel cells to
`base + a * workers + b * relations + c * workers * relations`, in
milliseconds:

| environment | base | a | b | c | mean error |
| --- | ---: | ---: | ---: | ---: | ---: |
| three-node, session away from the master leader | 22.2 | 1.42 | 2.00 | 0.082 | 2.1% |
| three-node, session on the master leader's node | 23.9 | 1.38 | 1.80 | 0.112 | 1.3% |
| single-node | 24.1 | 1.47 | 1.83 | 0.114 | 2.3% |
| laptop | 15.7 | 1.27 | 0.77 | 0.155 | 6.3% |

The serial scan itself takes 0.15 ms per partition on the AWS clusters, so at
most that much of `b` is scan work.

The query of #36424, `select count(*) from pt600` with every setting at its
default, plans a 2-worker Parallel Append on these builds:

| environment | serial | default plan | ratio |
| --- | ---: | ---: | ---: |
| three-node | 82 ms | 1,289 ms | 15.6 |
| single-node | 85 ms | 1,232 ms | 14.5 |
| laptop | 55 ms | 604 ms | 10.9 |

### What the measurements establish

**The catalog read count is exact and the same everywhere.** Every worker made
22 + 6 R reads in all three environments and at every worker count. The count
is a property of the plan. Only the time each read takes varies.

**The delay is linear in the relation count.** At a fixed worker count a
straight line in R fits every environment with R-squared above 0.998. A table
with 100 partitions and the 600-partition table pruned to 100 took the same
time, 240 ms and 241 ms at 2 workers, so partitions pruned at plan time cost
a worker nothing.

**Catalog reads are the delay once a plan has many relations.** On the
three-node cluster at one worker, the reads took 7.8 ms of 29.2 ms for one
relation and 974 ms of 1,273 ms for 600. A one-relation probe therefore
understates how much of the launch is catalog work.

**The delay is processing time per read, not distance to the master.** A read
took 0.24 ms with the master on the session's node and 0.27 ms with the master
leader on another node in the zone, and the single-node cluster's `b` is within
10% of the three-node cluster's. The laptop's 0.13 ms per read comes with both
faster cores and no TLS, and the measurements do not separate the two.

**Workers slow each other down.** The time per read rose from 0.27 ms at one
worker to 0.35 ms at 12 on the three-node cluster, and from 0.13 ms to 0.36 ms
on the laptop. A fit without the `c` term misses by 45% to 134% on average,
against 1% to 6% with it.

**The per-worker part matches the earlier one-relation probe.** At one relation
the fit in the worker count is 25.8 ms + 1.82 ms per worker. A probe on
2026-09-16, on a three-node cluster of the same instance type, gave 29.3 ms +
1.68 ms per worker.

**The `count(*)` queries show the delay, not the effect of the charge on plan
choice.** The planner costs were identical in all three environments:
16,209.81 serial and 12,183.11 for the 2-worker plan of the #36424 query.
Raising `parallel_setup_cost` by `120 * 600` made the planner choose the
serial plan at every worker count from 1 to 8. For a table of 10 partitions
and 200,000 rows, raising `parallel_setup_cost` by `120 * 10` left the
2-worker plan in place, at 12,419.92 against 15,970.50 serial. Neither result
shows that the charge is the right size. The planner costs the scan under a
pushed-down aggregate as if every row came back to PostgreSQL (#34090), and a
parallel plan divides that overcharge among its workers, so part of each
parallel plan's cost advantage is the overcharge and not the missing launch
charge. How large a part was not measured. Plan choice on a query without an
aggregate was measured for a one-relation plan only (A one-relation plan under
a LIMIT).

### Catalog preloading

With the tserver gflag `ysql_catalog_preload_additional_tables` set to true,
a new backend preloads additional catalog tables at startup. A second pass
measured the same sweep with the flag on:

| environment | base | a | b | c | mean error |
| --- | ---: | ---: | ---: | ---: | ---: |
| three-node, session away from the master leader | 129.9 | 11.9 | 0.23 | 0.022 | 5.5% |
| three-node, session on the master leader's node | 123.4 | 12.4 | 0.30 | 0.016 | 6.2% |
| single-node | 129.8 | 12.3 | 0.21 | 0.021 | 5.0% |
| laptop | 78.3 | 12.0 | 0.10 | 0.012 | 2.0% |

Every worker made 13 catalog reads whatever the relation count. The time per
relation fell from about 2 ms to 0.2 to 0.3 ms on the AWS clusters, which
includes the scan itself, while `base` grew about five times and `a` about
eight times. The fit is rougher than in the first pass because the time grows
faster than linearly past 8 workers.

| query, 2 workers | environment | serial | flag off | flag on |
| --- | --- | ---: | ---: | ---: |
| `count(*)`, 600 partitions | three-node | 82 ms | 1,289 ms | 289 ms |
| `count(*)`, 600 partitions | laptop | 55 ms | 604 ms | 159 ms |
| `count(*)`, 10 partitions, 200,000 rows | three-node | 42 ms | 53 ms | 163 ms |
| `count(*)`, 10 partitions, 200,000 rows | laptop | 23 ms | 25 ms | 103 ms |

At 2 workers the two settings cross at about 70 relations on the AWS clusters
and about 90 on the laptop. Below that, preloading makes a parallel plan slower
to start. Serial times are from the first pass, and the second pass's were
within 4 ms of them.

The fixed delay is a property of the database and of what is preloaded, not of
the plan. A backend preloads the catalog at startup when
`ysql_catalog_preload_additional_tables` is true,
`ysql_catalog_preload_additional_table_list` is not empty, or
`ysql_use_relcache_file` is false. Only the first two were measured. The
preload fetches 18 catalog tables whole, among them `pg_class`, `pg_attribute`,
`pg_index`, `pg_constraint` and `pg_type`, together with the tables the list
names. `YBLoadRelations()` then builds a relcache entry for every relation in
the database. The boolean gflag stands for a list of eight tables, one of
which is `pg_proc`. The sweep above ran in a database of 714 tables.

A further run on the three-node cluster on 2026-11-16 measured a one-table
parallel `count(*)` at one worker, from a node that does not host the master
leader, under five settings of the two gflags. With only the scanned table in
the database:

| preload gflags | execution time |
| --- | ---: |
| neither | 25 to 26 ms |
| list naming `pg_statistic` | 68 ms |
| list naming `pg_proc` | 131 to 132 ms |
| boolean | 136 ms |
| boolean, and list naming `pg_statistic` | 133 to 136 ms |

Other databases added one kind of object to the one-table database:

| added to the database | added delay | under |
| --- | ---: | --- |
| 1,000 two-column tables, each with a primary key | 28 to 31 ms | all four preload settings |
| 3,000 such tables | 90 to 94 ms | all four preload settings |
| 500 tables of 41 columns | 48 to 49 ms | all four preload settings |
| 3,000 schemas | under 4 ms | all four preload settings |
| 8,159 `pg_statistic` rows, 3.8 MB, on top of the 41-column tables | 10 to 13 ms | both settings whose list names `pg_statistic` |
| 1,000 SQL functions | 46 to 47 ms | list naming `pg_proc` |
| 3,000 SQL functions | 200 to 206 ms | list naming `pg_proc`, and both settings with the boolean |
| 6,000 SQL functions | 567 to 573 ms | list naming `pg_proc` |

An addition changed nothing measurable where the setting does not preload the
table the addition goes into: functions under the list naming `pg_statistic`,
and statistics under the boolean alone or the list naming `pg_proc`. With
neither gflag set, every database took 25 to 30 ms with the same 27 catalog
reads, and so did a scan of one of the 41-column tables.

The delay is linear in the tables and faster than linear in the functions.
`YbPreloadCatalogCache()` groups the `pg_proc` rows into one list per function
name, and finds the list for a row by comparing the row's name with the lists
made so far, one after another. The comparisons therefore grow with the square
of the number of distinct function names. Counted for `pg_proc` rows taken in
OID order, a database with no user functions needs 4.5 million comparisons and
the three additions need 3.2, 12.7 and 34.5 million more. If the comparisons
are the whole of the functions' delay, one comparison takes 14 to 17 ns; the
delay was not profiled. At 14 ns the 4.5 million comparisons take 63 ms, and
in the one-table database the list naming `pg_proc` took 63 to 64 ms longer
than the list naming `pg_statistic`.

The preload term of the model comes from these two tables. A database with no
user objects has 391 `pg_class` rows, 3,712 `pg_attribute` rows and 2,747
distinct function names, a two-column table with a primary key adds 2 and 10,
and a 41-column table adds 2 and 49 (counted on master
d1ca2bb434415fbddfd59c1476c40f866e505b78). The two table additions then give
0.0061 ms for each relation and 0.0017 ms for each attribute, the statistics
rows 0.0014 ms each, and the functions 14 to 17 ns for each pair of names,
taken as 16. The list naming `pg_statistic` leaves 33 ms of its 42 ms over the
launch without preloading as the fixed part. At 127 cost units per
millisecond those are the 4,200, 0.77, 0.22, 0.18 and 0.002 of the model.

On the laptop on 2026-11-19, with the boolean gflag and a build of this
change, a one-table database was charged 12,867, which is the model's value
for its 393 relations, 3,722 attributes and 2,747 names, and the launch at 2
workers took 58 ms. 300 more two-column tables raised the charge by 1,122 and
the launch by 5.5 ms. Each worker made 9 catalog reads.

Both tables are at one worker. Repeat runs differed by up to 7 ms at one
worker, 15 ms at four and 39 ms at eight, so the additions were not compared
across worker counts. On the laptop, measured on 2026-11-14 with the boolean
gflag, the one-table database took 79 ms, 1,000 tables added 19 ms and 3,000
functions added 77 ms.

### A one-relation plan under a LIMIT

Measured 2026-11-18 with the table and a query of #36851: `ord`, 3,000,000
rows with a range primary key split into three tablets, not colocated, and

```
SELECT id, k2, status, amt FROM ord WHERE k2 = 500 ORDER BY id DESC LIMIT 200
```

One row in 1,000 matches `k2 = 500`. The serial plan is a backward scan of the
primary key with the LIMIT pushed down, and it reads 199,500 rows in one
request. The planner costs it at 26,317 against 16,218 for the 2-worker plan
and 11,603 for the 8-worker plan, a Gather Merge over a Parallel Index Scan
Backward, within 0.2% in all three environments.

The three-node cluster had the preload gflags at their defaults and the
single-node cluster had `ysql_catalog_preload_additional_tables` set to true.
The laptop ran build `0b04a0500215fa8662f97f4f7e6be050e6a5c19d` with the
preload gflags and `max_worker_processes` at their defaults, so it launched 6
of 8 planned workers. Each figure is the median of five or six runs in one
session after a discarded first run.

The launch alone was measured with the same query restricted to
`id >= 2999000`, a range of 1,000 rows that its serial plan scans in 1 ms or
less, under `yb_test_force_parallel = force`. A Gather Merge returns its first
row only after every worker has delivered a row or finished, so the time to
the first row is the launch. In milliseconds:

| workers planned | three-node, preload off | single-node, preload on | laptop, preload off |
| ---: | ---: | ---: | ---: |
| 1 | 27.7 | 129.6 | 15.1 |
| 2 | 27.8 | 130.8 | 14.8 |
| 4 | 29.9 | 156.8 | 18.7 |
| 8 | 35.6 | 174.9 | 24.2 |

A worker made 30 catalog reads with preloading off and 13 with it on. For the
query itself the counts were 26 and 10.

The query itself, in milliseconds:

| plan | three-node, preload off | single-node, preload on | laptop, preload off |
| --- | ---: | ---: | ---: |
| serial | 112 | 106 | 56 |
| 2 workers, first row | 142 | 243 | 71 |
| 2 workers, total | 180 | 282 | 90 |
| 8 workers, total | 210 | 369 | 109 |

**With preloading off the flat charge is about the launch.** The serial plan's
time is proportional to its scan's startup cost for LIMIT 10 to LIMIT 1,000, at
122 to 129 cost units per millisecond on the three-node cluster, 128 to 132 on
the single-node cluster and 234 to 252 on the laptop. At 127 and 245 units per
millisecond the launch is 3,500 to 4,500 units on the three-node cluster and
3,600 to 5,900 on the laptop, against 4,200 charged for one relation.

**With preloading on the launch is four to five times the flat charge.** 130
to 175 ms on the single-node cluster is 16,700 to 22,600 units at 129 units
per millisecond. On the laptop build, which had no preload term, the planner
chose the serial plan with `parallel_setup_cost` at 14,124 for 2 workers and
at 18,729 for 8, and the parallel plan at 9,000 and 14,126. The preload term
is about 12,900 in a database of one table, which with the flat charge is
about 17,000: in the measured range at 2 workers and below it at 8.

**The cluster of #36851 shows the preloading count.** The EXPLAIN output in the
issue has 47 catalog reads with 2 workers launched and 87 with 6, which is 10
for each added worker, the count measured here with preloading on. The issue
does not state the cluster's gflags.

**Launch is not all of the gap.** With preloading off the 2-worker plan still
takes 1.6 times the serial plan. A worker's rows reach the leader only when
16 kB of them are queued or the worker finishes, and a worker fetches three
`yb_parallel_range_size` ranges before it has its 200 rows, so the first row
arrives one launch and three range fetches after the start; the leader then
fetches one more range of its own. On the cost side, the Limit node adds a
prorated share of the scan's run cost to a serial plan whose startup cost
already covers the LIMIT's rows, which nearly doubles the serial plan's cost.
None of these is a launch cost, and this model addresses none of them.

### Where the model departs from the measurements

At the cost model's convention of roughly 300 cost units per millisecond, on
m6i.4xlarge:

| | flat | per worker | per relation | per worker per relation |
| --- | ---: | ---: | ---: | ---: |
| charged, for a partition with its primary key | 4,080 | 0 | 120 | 0 |
| measured, preload flag off | 6,900 | 430 | 570 | 30 |
| measured, preload flag on | 39,000 | 3,700 | 70 | 6 |

The measured columns are the fit coefficients, so up to 45 units of each
per-relation figure is scan work.

The conversion is not one number. On the three-node cluster on 2026-11-18,
serial scans of `ord` ran at 122 to 324 cost units per millisecond depending on
the scan type and on how many rows the scan returned, and the serial plan of
the #36851 query at 122 to 129. At 127 the measured rows of the table are 42%
of the figures shown.

- **The per-relation default is a lower bound.** 60 prices the three reads of
  a table or an index at the local round-trip cost, 120 for a partition with
  its primary key. The measured delay is 1.8 to 2.0 ms for such a partition,
  about five times the 120 at 300 units per millisecond and about twice at
  127.
- **Table properties are not counted.** A table with a NOT NULL column takes
  a fourth read. A table with a default, a generated column, a foreign key, a
  trigger or a policy takes one more, and the first such table in a worker's
  plan takes up to about 10 more once.
- **Nothing is charged per worker.** Neither the 1.4 ms per worker nor the
  0.08 to 0.11 ms per worker per relation enters the cost, so adding workers
  still lowers the cost of a plan whose launch gets slower.
- **The flat part undercharges at 300 units per millisecond.** It is 4,080
  against 6,900 measured. At the ratio of the #36851 query's serial plan the
  flat part is about the launch of a one-relation plan (A one-relation plan
  under a LIMIT).
- **The preload charge is calibrated at one worker and at 127 units per
  millisecond.** With preloading on, the delay grew by about 12 ms for each
  further worker, which is not charged. At 300 units per millisecond the
  charge is 42% of the measured delay.
- **The preload counts are those of the planning backend's last preload.**
  Relations created since then are not counted until the backend preloads
  again, in a new connection or at a full refresh of its caches.
- **Only four catalog tables are counted.** The other tables that the preload
  gflags name add to the fixed part: the boolean gflag's list took 4 to 5 ms
  more than a list naming `pg_proc` alone.
- **Partitions pruned at executor startup are counted.** The count is taken
  after plan-time pruning only, and a worker reads the catalog only for the
  partitions left after pruning at executor startup. A plan of 25 partitions
  that keeps one is charged for 25.
- **The count is by scan.** A table or an index that the plan scans twice is
  counted twice. A relcache entry is built once, so the second scan should
  add no read; this was not measured. A scan inside a SubPlan is not counted.
- **Scans that were not measured.** A TID scan and a scan of a foreign table
  count one relation each, and a view counts the relations scanned in its
  place. No test or measurement covers the three.
- **One zone only.** All nodes of the three-node cluster were in one
  availability zone. A master leader in another zone or region was not
  measured.

## When to recalibrate

Recalibrate when any of the following changes, because each one moves a term
the defaults absorb:

- **A PostgreSQL major version upgrade.** Catalog contents and layout change,
  so the reads per relation and per worker change directly.
- **Catalog preloading**, including the
  `ysql_catalog_preload_additional_tables`,
  `ysql_catalog_preload_additional_table_list`,
  `ysql_minimal_catalog_caches_preload` and `ysql_enable_read_request_caching`
  gflags, or any change to which catalogs a backend loads at startup. Only the
  first two were measured.
- **How a relcache entry is built**, including any change that lets a worker
  reuse entries the leader already has.
- **Worker startup or pggate initialization**, including how a worker attaches
  to shared memory.
- **The connection manager**, if parallel workers ever come from a pool rather
  than from new backends. That would remove the premise of the model, not just
  change its constants.
- **The units-per-millisecond convention** of the cost model, since the
  defaults are expressed in it, and any change to scan costing that moves the
  ratio for the serial plans a parallel plan competes with.

## How to recalibrate

1. Create a cluster and set `max_worker_processes` and `max_parallel_workers`
   well above the highest worker count in the sweep, through the
   `ysql_pg_conf_csv` tserver gflag.
2. Create a table partitioned into several hundred small partitions and
   analyze it. Choose predicates that leave a range of partition counts after
   plan-time pruning.
3. Connect to a node that does not host the master leader. In one session, for
   each partition count and each worker count, run
   `EXPLAIN (ANALYZE, DIST, SUMMARY ON, FORMAT JSON)` of an aggregate under
   `yb_test_force_parallel = force` with `max_parallel_workers_per_gather` set
   to the worker count.
4. Take at least eight repetitions for each cell and discard the first two.
   A coefficient of variation above roughly 10% means the cluster is too noisy
   or short of CPU at that worker count.
5. Confirm that Workers Launched equals Workers Planned in every sample, and
   that Catalog Read Requests divided by the worker count is the same at every
   worker count.
6. Fit `base + a * workers + b * relations + c * workers * relations` to the
   execution times. If the mean error is above a few percent, another term is
   scaling and the shape is no longer right.
7. Measure the cost units per millisecond of serial plans on the same cluster,
   for example from an ordered scan with a storage filter under a range of
   LIMIT values, whose time is proportional to its scan's startup cost.
8. Convert `b` to cost units at that ratio. With one Index Scan for each
   partition, `b` is the delay of a table and an index together, so half of it
   is the measured cost of one relation. Compare that half with
   `YB_DEFAULT_PARALLEL_SETUP_COST_PER_RELATION`. The default is not this
   figure: it is three catalog reads at `yb_local_roundtrip_cost`, which was a
   half to a fifth of the measured cost (Limits).
9. Run `org.yb.pgsql.TestPgRegressPlannerEstimates`. Its
   `yb.orig.parallel_launch_estimate` fails when a worker no longer makes three
   catalog reads for each table and index, and one more for a table with a NOT
   NULL column.

Changing the default moves plan choice for every query that scans more than a
few relations in parallel, so the parallel and partition regress suites need
their expected output reviewed after a change.

## Future direction

The catalog reads are arguably a defect to fix and not a cost to model. Handing
a worker the leader's relcache entries, or reusing warm workers across Gather
launches, would remove the per-relation delay without the fixed delay that
preloading adds.

Until then, two additions would bring the model to the measured shape: a
charge per worker and a charge per worker per relation. Each one changes plan
choice broadly and needs its own validation.

The charges need no value measured on the cluster. At one worker a catalog
read took 0.27 ms on the three-node cluster and 0.13 ms on the laptop, and the
#36851 query's serial plan ran at 127 and 245 cost units per millisecond, so a
read cost about 34 units on the one and about 32 on the other. The preload
delay carries over the same way: 136 ms on the three-node cluster and 79 ms on
the laptop for a one-table database are about 17,300 and 19,400 units. A
master leader in another zone or region was not measured.
