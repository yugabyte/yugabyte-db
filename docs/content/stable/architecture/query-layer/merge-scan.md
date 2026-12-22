---
title: Merge scan in YSQL
headerTitle: Merge scan
linkTitle: Merge scan
description: How the YSQL query planner reads several ordered ranges of an index and merges them, so that an ordered query needs no sort.
headcontent: Read several ordered ranges of an index and return one ordered result
menu:
  stable:
    identifier: merge-scan-ysql
    parent: architecture-query-layer
    weight: 300
type: docs
---

Merge scan is a YSQL query planner optimization for ordered queries, such as `ORDER BY ... LIMIT` queries.

For example, take an index on `(region, created_at)` and a query for the 10 newest orders across three of the regions combined. Within each region, the index already stores rows in `created_at` order. Without merge scan, the database reads every order from those three regions and sorts them all to find the newest 10. With merge scan, it reads the newest rows from each region's part of the index, merges them into one ordered result, and stops once it has 10.

In general, merge scan applies when a query asks for several values of an index column that comes before the ORDER BY column or columns in the index.

This makes such queries cheaper in the following ways:

- A query with a LIMIT reads only a few rows from each part of the index, instead of every matching row.
- The query needs no sort, so it uses less memory and CPU, and returns its first rows sooner.
- With a LIMIT, the cost depends on the LIMIT and the number of values, not on how many rows match, so it stays flat as the table grows.

Merge scan applies in two common cases:

- **IN lists.** A query such as `WHERE region IN ('east', 'west', 'north') ORDER BY created_at DESC LIMIT 10` on an index on `(region, created_at)`.
- **Bucket-based indexes.** A [bucket-based index](../../../develop/data-modeling/bucket-based-index-ysql/) spreads inserts on a timestamp or sequence across tablets by putting a bucket column in front of it. The planner treats the bucket values like an IN list, so merge scan is what keeps "latest N" queries and ordered pagination fast on these indexes.

Most queries need no changes to use merge scan. The planner chooses it by cost when the [requirements](#requirements) are met, except in the cases listed in [When the planner doesn't use merge scan](#when-the-planner-doesn-t-use-merge-scan).

## How merge scan works

An index returns rows in the order of a key column only where every key column before it has a single value. Consider an index on `(region, status, created_at)` and a query for the newest open orders in three regions:

```sql{.nocopy}
SELECT region, created_at, amount
FROM orders
WHERE region IN ('east', 'west', 'north') AND status = 'open'
ORDER BY created_at DESC
LIMIT 10;
```

The matching rows sit in three separate ranges of the index, one for each region, and each range is in `created_at` order. Merge scan reads each range as a stream, newest first, and repeatedly takes the newest row at the front of any stream:

```output{.nocopy}
region = 'west'    10:36, 10:21, 10:06, ...
region = 'east'    10:30, 10:15, 10:00, ...
region = 'north'   10:27, 10:12, 09:57, ...

merged             10:36 west, 10:30 east, 10:27 north, 10:21 west, 10:15 east, ...
```

Once it has 10 rows, it stops. Each stream contributes at most 10 rows, so a query over S streams reads at most S times LIMIT rows. Without merge scan, the database reads every open order in the three regions and sorts them all to find the newest 10.

The database sends the requests for all the streams together, so streams on different tablets are read at the same time. This doesn't use [parallel query](../../../additional-features/parallel-query/) workers, and the planner doesn't combine merge scan with a parallel scan of the same index.

## Requirements

Merge scan requires the [cost-based optimizer](../../../best-practices-operations/ysql-yb-enable-cbo/) to be set to `on`, which is the default for new universes deployed using yugabyted, YugabyteDB Anywhere, or YugabyteDB Aeon. Any other value of `yb_enable_cbo`, including `off` and the `legacy_*` modes, disables merge scan. If the cost-based optimizer isn't on in your cluster, turn it on for a session:

```sql
SET yb_enable_cbo = on;
```

Three configuration parameters control merge scan and the conditions the planner derives for it:

| Parameter | Purpose | Default |
| :-------- | :------ | :------ |
| [yb_max_merge_scan_streams](../../../reference/configuration/yb-tserver/#yb-max-merge-scan-streams) | Maximum number of streams in one merge scan. 0 disables merge scan, except in queries with a [`merge=on` hint](#control-merge-scan-with-a-hint). Range 0 to 1024. | `64` |
| [yb_enable_derived_saops](../../../reference/configuration/yb-tserver/#yb-enable-derived-saops) | Derives the condition `bucket IN (0, 1, ..., N-1)` for a bucket column, so that ordered queries on a bucket-based index read every bucket without listing them. Not needed for IN lists written in the query. Has no effect when merge scan is disabled. | `true` |
| [yb_enable_derived_equalities](../../../reference/configuration/yb-tserver/#yb-enable-derived-equalities) | Computes the value of a stored generated column or index expression from equality conditions on the columns it's computed from, so that a point lookup on a bucket-based index reads one bucket. Doesn't use merge scan and doesn't require the cost-based optimizer. | `true` |

`yb_max_merge_scan_streams` was previously named `yb_max_saop_merge_streams`. The old name still works, and setting either name sets the same parameter.

## Examples

The examples use a three-node universe with a replication factor of 3. Follow the [setup instructions](../../../explore/cluster-setup-local/#multi-node-universe) to start one and connect using ysqlsh.

### Read the newest rows for several values

Create a table of orders with an index on region, status, and time, and load 100,000 rows:

```sql
CREATE TABLE orders (
    id         bigint PRIMARY KEY,
    region     text NOT NULL,
    status     text NOT NULL,
    created_at timestamptz NOT NULL,
    amount     numeric
);

CREATE INDEX orders_region_status_idx ON orders (
    region ASC,
    status ASC,
    created_at ASC
) INCLUDE (amount);

INSERT INTO orders
SELECT g,
       (ARRAY['east', 'west', 'north', 'south', 'central'])[g % 5 + 1],
       (ARRAY['open', 'shipped', 'closed'])[g % 3 + 1],
       '2026-01-01 00:00:00+00'::timestamptz + g * interval '1 minute',
       g % 1000 / 10.0
FROM generate_series(1, 100000) AS g;

ANALYZE orders;
```

Get the 10 newest open orders in three regions:

```sql
EXPLAIN (ANALYZE, DIST, COSTS off, SUMMARY off)
SELECT region, created_at, amount
FROM orders
WHERE region IN ('east', 'west', 'north') AND status = 'open'
ORDER BY created_at DESC
LIMIT 10;
```

```output
 Limit (actual time=1.024..1.031 rows=10 loops=1)
   ->  Index Only Scan Backward using orders_region_status_idx on orders (actual time=1.022..1.028 rows=10 loops=1)
         Index Cond: ((region = ANY ('{east,west,north}'::text[])) AND (status = 'open'::text))
         Merge Sort Key: created_at DESC
         Merge Stream Key: region, status
         Merge Streams: 3
         Heap Fetches: 0
         Storage Index Read Requests: 1
         Storage Index Read Execution Time: 0.494 ms
         Storage Index Read Ops: 3
         Storage Index Rows Scanned: 30
```

The plan has no Sort node. The scan reads the index backward as three streams, one for each region, and merges them on `created_at DESC`. `Storage Index Rows Scanned: 30` shows that each stream returned at most 10 rows.

To compare, turn off merge scan for the session and run the same query:

```sql
SET yb_max_merge_scan_streams = 0;
```

```output
 Limit (actual time=18.852..18.854 rows=10 loops=1)
   ->  Sort (actual time=18.851..18.852 rows=10 loops=1)
         Sort Key: created_at DESC
         Sort Method: top-N heapsort  Memory: 26kB
         ->  Index Only Scan using orders_region_status_idx on orders (actual time=1.035..15.554 rows=19999 loops=1)
               Index Cond: ((region = ANY ('{east,west,north}'::text[])) AND (status = 'open'::text))
               Heap Fetches: 0
               Storage Index Read Requests: 20
               Storage Index Read Execution Time: 8.129 ms
               Storage Index Read Ops: 20
               Storage Index Rows Scanned: 19999
```

Without merge scan, the query reads all 19,999 open orders in the three regions and sorts them to return 10. Turn merge scan back on:

```sql
SET yb_max_merge_scan_streams = 64;
```

### Read the newest rows from a bucket-based index

A bucket-based index on a timestamp holds each bucket as a separate range, in time order, like the regions in the preceding example. The [bucket-based index examples](../../../develop/data-modeling/bucket-based-index-ysql/#examples) create a `readings` table with the following index, which puts three buckets, computed from `recorded_at`, in front of `recorded_at`:

```sql
CREATE INDEX readings_recorded_at_idx ON readings (
    (yb_hash_code(recorded_at) % 3) ASC,
    recorded_at ASC
) INCLUDE (device_id, value)
SPLIT AT VALUES ((1), (2));
```

Get the 1000 most recent readings:

```sql
EXPLAIN (ANALYZE, DIST, COSTS off, SUMMARY off)
SELECT recorded_at, device_id, value
FROM readings
ORDER BY recorded_at DESC
LIMIT 1000;
```

```output
 Limit (actual time=1.764..2.088 rows=1000 loops=1)
   ->  Index Only Scan Backward using readings_recorded_at_idx on readings (actual time=1.763..1.934 rows=1000 loops=1)
         Index Cond: (((yb_hash_code(recorded_at) % 3)) = ANY ('{0,1,2}'::integer[]))
         Merge Sort Key: recorded_at DESC
         Merge Stream Key: (yb_hash_code(recorded_at) % 3)
         Merge Streams: 3
         Heap Fetches: 0
         Storage Index Read Requests: 1
         Storage Index Read Execution Time: 1.117 ms
         Storage Index Read Ops: 3
         Storage Index Rows Scanned: 3000
```

The query has no IN list. The planner derived `(yb_hash_code(recorded_at) % 3) = ANY ('{0,1,2}')` from the bucket expression in the index, which is what `yb_enable_derived_saops` controls, and merged one stream for each bucket. For how to create bucket-based indexes and more examples, see [Bucket-based indexes](../../../develop/data-modeling/bucket-based-index-ysql/).

## How the planner chooses the streams

Merge scan looks at the index columns from the first one through the last column in the query's ORDER BY. Each of those columns has one of two roles:

- **Sort key**: the ORDER BY columns, which the streams are merged on. A query can order by one column or several. EXPLAIN shows these as `Merge Sort Key`.
- **Stream key**: every other column in that range. Each needs a condition that limits it to a known set of values. EXPLAIN shows these as `Merge Stream Key`.

Each combination of values that the query allows for the stream key columns is one stream:

- An IN list, or `= ANY (ARRAY[...])`, on a key column contributes one stream for each value.
- An equality condition on a key column contributes one value, so it doesn't add streams. `Merge Stream Key` lists the column, as `status` in the preceding example.
- A bucket column contributes one stream for each bucket, through the condition that `yb_enable_derived_saops` derives. See [Bucket-based indexes](../../../develop/data-modeling/bucket-based-index-ysql/).

The number of streams is the product of these counts. For example, three regions and two statuses is six streams:

```sql
EXPLAIN (COSTS off)
SELECT region, status, created_at, amount
FROM orders
WHERE region IN ('east', 'west', 'north') AND status IN ('open', 'shipped')
ORDER BY created_at DESC
LIMIT 10;
```

```output
 Limit
   ->  Index Only Scan Backward using orders_region_status_idx on orders
         Index Cond: ((region = ANY ('{east,west,north}'::text[])) AND (status = ANY ('{open,shipped}'::text[])))
         Merge Sort Key: created_at DESC
         Merge Stream Key: region, status
         Merge Streams: 6
```

If the product is greater than `yb_max_merge_scan_streams`, the planner doesn't use merge scan for the query and doesn't report an error. With `yb_max_merge_scan_streams` set to 4, the same query sorts:

```output
 Limit
   ->  Sort
         Sort Key: created_at DESC
         ->  Index Only Scan using orders_region_status_idx on orders
               Index Cond: ((region = ANY ('{east,west,north}'::text[])) AND (status = ANY ('{open,shipped}'::text[])))
```

### Ordering by several columns

The sort key can have several columns, and a stream key column can sit between two of them. In the following query, `region` and `created_at` are the sort key, and `status`, which comes between them in the index, is the stream key:

```sql
EXPLAIN (COSTS off)
SELECT region, status, created_at, amount
FROM orders
WHERE status IN ('open', 'shipped')
ORDER BY region DESC, created_at DESC
LIMIT 10;
```

```output
 Limit
   ->  Index Only Scan Backward using orders_region_status_idx on orders
         Index Cond: (status = ANY ('{open,shipped}'::text[]))
         Merge Sort Key: region DESC, created_at DESC
         Merge Stream Key: status
         Merge Streams: 2
```

If the index can return only the first part of the ORDER BY in order, merge scan merges on that part, and the planner adds an Incremental Sort for the rest. This happens when the ORDER BY mixes directions that the index can't match, or when an index column between two ORDER BY columns has no condition. For example, the index is ascending on both `status` and `created_at`, so `ORDER BY status, created_at DESC` merges on `status` only:

```output
 Limit
   ->  Incremental Sort
         Sort Key: status, created_at DESC
         Presorted Key: status
         ->  Index Only Scan using orders_region_status_idx on orders
               Index Cond: (region = ANY ('{east,west,north}'::text[]))
               Merge Sort Key: status
               Merge Stream Key: region
               Merge Streams: 3
```

As with any index scan, the planner treats columns that the query sets equal, such as `c1 = c2`, as having the same order, and merge scan follows suit. On an index on `(bucket, c1, c2, c3)` with `WHERE c1 = c2`:

- `ORDER BY c2`: `c1` replaces `c2` as the sort key, because `c1` comes first in the index. EXPLAIN shows `Merge Sort Key: c1`.
- `ORDER BY c1, c3`: `c2` is part of the sort key, not the stream key, even though the query doesn't order by it. It always equals `c1`, so it needs no condition of its own. EXPLAIN shows `Merge Sort Key: c1, c2, c3`.

Merge scan works on both range-sharded and hash-sharded key columns. A query that orders by the stream key columns themselves, such as `ORDER BY region, status, created_at`, doesn't need merge scan, because the index already returns rows in that order.

## Read the EXPLAIN output

When the planner uses merge scan, the index scan node includes these properties:

- Merge Sort Key: the ORDER BY column or columns that the streams are merged on.
- Merge Stream Key: the index columns or expressions whose values define the streams. This includes columns with an IN list, bucket expressions, and columns filtered by equality.
- Merge Streams: the number of streams the planner expects to merge.
- Merge Cond: the conditions that define the streams. This includes the equality conditions on stream key columns. Shown only with `EXPLAIN (VERBOSE)`.

For example, the first query in [Read the newest rows for several values](#read-the-newest-rows-for-several-values) with VERBOSE shows the following:

```output
 Limit
   Output: region, created_at, amount
   ->  Index Only Scan Backward using orders_region_status_idx on page.orders
         Output: region, created_at, amount
         Index Cond: ((orders.region = ANY ('{east,west,north}'::text[])) AND (orders.status = 'open'::text))
         Merge Sort Key: orders.created_at DESC
         Merge Stream Key: orders.region, orders.status
         Merge Streams: 3
         Merge Cond: ((orders.region = ANY ('{east,west,north}'::text[])) AND (orders.status = 'open'::text))
 Query Identifier: -4120745753511322139
```

If an ordered query shows a Sort node and none of these properties, the planner didn't use merge scan. See [Troubleshooting](#troubleshooting).

## When the planner doesn't use merge scan

The planner chooses plans by cost. Merging has a per-row cost that grows with the number of streams, so the planner can prefer a plan without merge scan, especially for a query without a LIMIT. In addition, the planner doesn't use merge scan in the following cases:

- The query needs more streams than `yb_max_merge_scan_streams`.
- `yb_enable_cbo` isn't `on`.
- The IN list is a parameter of a prepared statement that runs with a generic plan, such as `region = ANY ($1)` or `region IN ($1, $2, $3)`. The planner can't count the streams until it knows the values. A custom plan for the same statement uses merge scan. Parameters elsewhere in the query, such as a bound on the ordered column, don't prevent merge scan, and neither do the conditions derived for a bucket column.
- The plan is a parallel query plan. Merge scan reads its streams at the same time without parallel query workers, and isn't combined with them.
- The table is a temporary table.
- The scan is an input of a hash join, or the inner side of a batched nested loop join. Merge scan is used for the outer side of a batched nested loop join.

## Control merge scan with a hint

You can turn merge scan on or off for a scan of one index using the `merge` option of a [pg_hint_plan](../../../launch-and-manage/monitor-and-alert/query-tuning/pg-hint-plan/) `IndexScan` or `IndexOnlyScan` hint. Put the option in parentheses after the index name, or after the table name to apply it to every index on the table. For example, to keep the planner from using merge scan for the first query in [Read the newest rows for several values](#read-the-newest-rows-for-several-values):

```sql
/*+ IndexOnlyScan(orders orders_region_status_idx (merge=off)) */
EXPLAIN (COSTS off)
SELECT region, created_at, amount
FROM orders
WHERE region IN ('east', 'west', 'north') AND status = 'open'
ORDER BY created_at DESC
LIMIT 10;
```

```output
 Limit
   ->  Sort
         Sort Key: created_at DESC
         ->  Index Only Scan using orders_region_status_idx on orders
               Index Cond: ((region = ANY ('{east,west,north}'::text[])) AND (status = 'open'::text))
```

The option works as follows:

- `merge=off` keeps the planner from using merge scan on the index.
- `merge=on` makes the planner use merge scan on the index if the query can use it, even when a plan with a Sort costs less. If `yb_max_merge_scan_streams` is 0, the planner allows up to 64 streams for the query. Any other value of `yb_max_merge_scan_streams` still applies: if the query needs more streams than that, the planner doesn't use merge scan.
- Neither value changes the other [requirements](#requirements). For example, `merge=on` has no effect if `yb_enable_cbo` isn't `on`.

When a plan uses merge scan, the hints that `EXPLAIN (HINTS on)` generates for it include `(merge = on)`. As a result, a plan that you pin using [query plan management](../../../launch-and-manage/monitor-and-alert/query-tuning/query-plan-manage/) continues to use merge scan.

## Troubleshooting

### The plan has a Sort node instead of a merge scan

Check the following:

- `yb_enable_cbo` is `on`.
- `yb_max_merge_scan_streams` is greater than 0 and at least the number of streams the query needs.
- The query doesn't have a [`merge=off` hint](#control-merge-scan-with-a-hint) for the index.
- The query orders by the index columns that follow the stream key columns, in the index's order or exactly the reverse.
- None of the cases in [When the planner doesn't use merge scan](#when-the-planner-doesn-t-use-merge-scan) applies.

For a bucket-based index, also see [Troubleshooting bucket-based indexes](../../../develop/data-modeling/bucket-based-index-ysql/#troubleshooting).

### A query fails with "has no usable bound condition"

The error `merge scan stream key column "<column>" has no usable bound condition` indicates a planner bug. To work around it, run `SET yb_max_merge_scan_streams = 0` in the session, or add a [`merge=off` hint](#control-merge-scan-with-a-hint) if the query has a `merge=on` hint, including one from a pinned plan. Then contact [Yugabyte Support](https://support.yugabyte.com/hc/en-us/requests/new?ticket_form_id=360003113431).

## Learn more

- [Bucket-based indexes](../../../develop/data-modeling/bucket-based-index-ysql/)
- [Query planner](../planner-optimizer/)
- [Enable cost-based optimizer](../../../best-practices-operations/ysql-yb-enable-cbo/)
- [EXPLAIN](../../../api/ysql/the-sql-language/statements/perf_explain/)
