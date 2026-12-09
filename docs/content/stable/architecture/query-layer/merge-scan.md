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

Merge scan is a YSQL query planner optimization for queries that return rows in index order, such as `ORDER BY ... LIMIT` queries, when the query asks for several values of an index column that comes before the ordered column. Instead of reading every matching row and sorting the result, the database reads the part of the index for each value, which is already in order, and merges those parts into one ordered result.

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

## Requirements

Merge scan requires the [cost-based optimizer](../../../best-practices-operations/ysql-yb-enable-cbo/) to be set to `on`, which is the default for new universes deployed using yugabyted, YugabyteDB Anywhere, or YugabyteDB Aeon. Any other value of `yb_enable_cbo`, including `off` and the `legacy_*` modes, disables merge scan. If the cost-based optimizer isn't on in your cluster, turn it on for a session:

```sql
SET yb_enable_cbo = on;
```

Three configuration parameters control merge scan and the conditions the planner derives for it:

| Parameter | Purpose | Default |
| :-------- | :------ | :------ |
| [yb_max_merge_scan_streams](../../../reference/configuration/yb-tserver/#yb-max-merge-scan-streams) | Maximum number of streams in one merge scan. 0 disables merge scan. Range 0 to 1024. | `64` |
| [yb_enable_derived_saops](../../../reference/configuration/yb-tserver/#yb-enable-derived-saops) | Derives the condition `bucket IN (0, 1, ..., N-1)` for a bucket column, so that ordered queries on a bucket-based index read every bucket without listing them. Not needed for IN lists written in the query. Has no effect when `yb_max_merge_scan_streams` is 0. | `true` |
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

A bucket-based index on a timestamp holds each bucket as a separate range, in time order, like the regions in the preceding example. With the `readings` table and index from the [bucket-based index examples](../../../develop/data-modeling/bucket-based-index-ysql/#examples), which has three buckets, get the 1000 most recent readings:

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

The stream key is the set of index columns before the ordered column. Each combination of values that the query allows for those columns is one stream:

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

Merge scan works on both range-sharded and hash-sharded key columns. A query that orders by the stream key columns themselves, such as `ORDER BY region, status, created_at`, doesn't need merge scan, because the index already returns rows in that order.

## Read the EXPLAIN output

When the planner uses merge scan, the index scan node includes these properties:

- Merge Sort Key: the columns the streams are merged on.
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
- The plan is a parallel query plan.
- The table is a temporary table.
- The scan is an input of a hash join, or the inner side of a batched nested loop join. Merge scan is used for the outer side of a batched nested loop join.

## Troubleshooting

### The plan has a Sort node instead of a merge scan

Check the following:

- `yb_enable_cbo` is `on`.
- `yb_max_merge_scan_streams` is greater than 0 and at least the number of streams the query needs.
- The query orders by the index columns that follow the stream key columns, in the index's order or exactly the reverse.
- None of the cases in [When the planner doesn't use merge scan](#when-the-planner-doesn-t-use-merge-scan) applies.

For a bucket-based index, also see [Troubleshooting bucket-based indexes](../../../develop/data-modeling/bucket-based-index-ysql/#troubleshooting).

### A query fails with "has no usable bound condition"

The error `merge scan stream key column "<column>" has no usable bound condition` indicates a planner bug. To work around it, run `SET yb_max_merge_scan_streams = 0` in the session, and contact [Yugabyte Support](https://support.yugabyte.com/hc/en-us/requests/new?ticket_form_id=360003113431).

## Learn more

- [Bucket-based indexes](../../../develop/data-modeling/bucket-based-index-ysql/)
- [Query planner](../planner-optimizer/)
- [Enable cost-based optimizer](../../../best-practices-operations/ysql-yb-enable-cbo/)
- [EXPLAIN](../../../api/ysql/the-sql-language/statements/perf_explain/)
