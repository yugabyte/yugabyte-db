---
title: Bucket-based indexes in YugabyteDB YSQL
headerTitle: Bucket-based indexes
linkTitle: Bucket-based indexes
description: Use bucket-based indexes to spread writes and reads that would concentrate on one tablet, and still read rows in order.
headContent: Avoid hot shards and preserve order on ever-increasing and popular values
menu:
  stable_develop:
    identifier: bucket-based-index-ysql
    parent: data-modeling
    weight: 310
tags:
  other: ysql
type: docs
---

A bucket-based index spreads inserts on an ever-increasing value, such as a timestamp or a sequence number, across tablets, and still lets queries read rows in that value's order. It gives you the distribution of hash sharding and the ordered reads of range sharding on the same index. Because the rows are spread across tablets, so are the reads: queries for the most recent rows, or for one popular value, no longer all go to the same tablet.

You don't change your queries to use one. You write the same `ORDER BY ... LIMIT` query that you would run against any index, and the query planner works out which parts of the index to read.

## How it works

Consider a table of sensor readings, where the most common query returns the 1000 most recent readings. Each of the usual ways to index the reading time has a drawback. A range-sharded index creates a hot shard, and a hash-sharded index makes range queries expensive, because it has to read every row and sort them. A bucket-based index avoids both.

| Index on the reading time | Where inserts go | How the database finds the 1000 most recent readings |
| :--- | :--- | :--- |
| Range-sharded | All to the one tablet that holds the newest times, a [hot shard](../hot-shards-ysql/) | Reads one contiguous range |
| Hash-sharded | Spread across tablets | Reads every row from every tablet, then sorts them |
| Bucket-based | Spread across N tablets | Reads up to 1000 rows from each tablet, then merges them |

A bucket-based index puts a bucket column in front of the indexed column. The bucket column holds `yb_hash_code(recorded_at) % N`, which assigns each row to one of N buckets, and each bucket gets its own tablet. Inside a bucket, rows are stored in `recorded_at` order.

To find the 1000 most recent readings, the database reads each bucket newest first, and merges the N ordered streams until it has 1000 rows. This is a [merge scan](../../../architecture/query-layer/merge-scan/). A lookup of one value, such as `WHERE recorded_at = '2026-02-01 12:00:00+00'`, reads only the bucket that holds that value. In both cases, the planner recognizes the bucket expression in the index and adds the bucket condition to the query itself.

## When to use a bucket-based index

Use a bucket-based index when the leading column of an index increases with each insert, and your queries read rows in that column's order. For example:

- Tables indexed by insert time with "latest N" queries, such as event logs, audit trails, and feeds.
- Tables keyed by a sequence, where new rows always get the highest values.
- Keyset pagination over time-ordered rows.

A bucket-based index also helps when many queries read the same value of a column, such as one zip code or one customer, and that value's rows are all stored in one tablet. Put the bucket column in front of that column, with the bucket computed from a column that varies within the value, such as the primary key. Each query then reads from all N tablets instead of one, which spreads the load at the cost of more requests per query. For an example, see [Hot shards](../hot-shards-ysql/#put-a-bucket-in-front-of-the-popular-column).

You don't need one in the following cases:

- The leading column is already spread out, such as a UUID. Inserts don't concentrate on one tablet.
- Queries only look up rows by equality. A hash-sharded index distributes the inserts and serves those lookups.

## Requirements

Bucket-based indexes need the [cost-based optimizer](../../../best-practices-operations/ysql-yb-enable-cbo/) to be set to `on`, which is the default for new universes deployed using yugabyted, YugabyteDB Anywhere, or YugabyteDB Aeon. Everything else is on by default in v2026.2: merge scan, and the two parameters that add bucket conditions to queries, `yb_enable_derived_saops` for ordered reads and `yb_enable_derived_equalities` for lookups. For details, see [Merge scan requirements](../../../architecture/query-layer/merge-scan/#requirements).

## Create a bucket-based index

For a secondary index, make the bucket expression the first key column:

```sql
CREATE INDEX index_name ON table_name (
    (yb_hash_code(<hash_columns>) % <buckets>) ASC,
    <ordered_column> ASC
) SPLIT AT VALUES ((1), (2), ..., (<buckets> - 1));
```

For a primary key, add a stored generated bucket column and make it the first key column. Every column the bucket is computed from must also be part of the key:

```sql
CREATE TABLE table_name (
    ...
    bucket int GENERATED ALWAYS AS (yb_hash_code(<hash_columns>) % <buckets>) STORED,
    PRIMARY KEY (bucket ASC, <ordered_column> ASC, <other_hash_columns>, ...)
) SPLIT AT VALUES ((1), (2), ..., (<buckets> - 1));
```

`SPLIT AT VALUES ((1), (2), ..., (N-1))` creates one tablet per bucket. Without it, the index starts as a single tablet, and inserts aren't distributed until the tablet [splits automatically](../../../architecture/docdb-sharding/tablet-splitting/).

Define the bucket column so that the planner recognizes it:

- Use [yb_hash_code()](../../../api/ysql/exprs/func_yb_hash_code/) modulo a positive integer constant in the form `(yb_hash_code(<hash_columns>) % <buckets>)`. The planner will not recognize any other form.
- Make the bucket formula an index expression or a `GENERATED ALWAYS AS ... STORED` column. If a DEFAULT expression or the application fills in the bucket column, the planner doesn't know how the value was computed, so it can't add the bucket condition to the query.
- Declare a generated bucket column as `int`. The planner doesn't use merge scan when it's `smallint` or `bigint` (issue {{<issue 34997>}}).
- Make the bucket the first key column, sorted ASC, so that `SPLIT AT VALUES` can give each bucket its own tablet.

### Primary keys and unique indexes

Uniqueness applies to the whole key, including the bucket. Compute the bucket only from columns that are also in the key. Then two rows with the same key values always get the same bucket, and the second one is rejected as a duplicate.

If the bucket uses a column outside the key, two rows with the same key values can get different buckets, and the index accepts both. For example, with `PRIMARY KEY (bucket, recorded_at)` and a bucket computed from `device_id`, two devices can store readings with the same `recorded_at`.

Choose the bucket formula for a primary key with care: changing it later requires a [table rewrite](../../../api/ysql/the-sql-language/statements/ddl_alter_table/#alter-table-operations-that-involve-a-table-rewrite).

### Choose the number of buckets

The number of buckets is a trade-off. More buckets spread inserts across more tablets, but every ordered query reads one stream per bucket: with a LIMIT, a query over N buckets reads up to N times LIMIT rows. A moderate number that divides evenly by the number of nodes, such as 3 or 6 in a three-node universe, spreads inserts evenly without making ordered queries read many streams.

The number of buckets can't exceed `yb_max_merge_scan_streams`, which defaults to 64. If a query would need more streams, the planner doesn't use merge scan for it, and doesn't report an error. An IN list on another index column multiplies the count: three buckets and `device_id IN (1, 2, 3, 4, 5)` is 15 streams.

The number of buckets is part of the index definition. To change it on a secondary index, drop the index and create it again. To change it on a primary key, drop the primary key, replace the bucket column, and add the primary key again. This is a [table rewrite](../../../api/ysql/the-sql-language/statements/ddl_alter_table/#alter-table-operations-that-involve-a-table-rewrite), and the rewritten table starts as a single tablet rather than one tablet per bucket.

## Examples

The examples use a three-node universe with a replication factor of 3. Follow the [setup instructions](../../../explore/cluster-setup-local/#multi-node-universe) to start one and connect using ysqlsh.

Create a table of sensor readings and a bucket-based index on the reading time, with three buckets:

```sql
CREATE TABLE readings (
    id          bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    device_id   int NOT NULL,
    recorded_at timestamptz NOT NULL,
    value       double precision
);

CREATE INDEX readings_recorded_at_idx ON readings (
    (yb_hash_code(recorded_at) % 3) ASC,
    recorded_at ASC
) INCLUDE (device_id, value)
SPLIT AT VALUES ((1), (2));
```

For comparison, the index that would create a hot shard is the following:

```sql{.nocopy}
CREATE INDEX readings_hot_idx ON readings (recorded_at ASC) INCLUDE (device_id, value);
```

Load 100,000 readings, one per minute from 100 devices, and update statistics:

```sql
INSERT INTO readings (device_id, recorded_at, value)
SELECT g % 100 + 1,
       '2026-01-01 00:00:00+00'::timestamptz + g * interval '1 minute',
       g % 1000 / 10.0
FROM generate_series(0, 99999) AS g;

ANALYZE readings;
```

### Read the latest rows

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

The plan has no Sort node. The planner added `(yb_hash_code(recorded_at) % 3) = ANY ('{0,1,2}')` to the index condition, read each bucket backward as an ordered stream, and merged the streams on `recorded_at DESC`. `Storage Index Rows Scanned: 3000` shows that each of the three buckets returned at most 1000 rows. For what each Merge property means, see [Read the EXPLAIN output](../../../architecture/query-layer/merge-scan/#read-the-explain-output).

To compare, turn off merge scan for the session and run the same query:

```sql
SET yb_max_merge_scan_streams = 0;
```

```output
 Limit (actual time=66.519..107.499 rows=1000 loops=1)
   ->  Gather Merge (actual time=66.518..107.379 rows=1000 loops=1)
         Workers Planned: 2
         Workers Launched: 2
         ->  Sort (actual time=23.301..23.311 rows=333 loops=3)
               Sort Key: recorded_at DESC
               Sort Method: top-N heapsort  Memory: 205kB
               Worker 0:  Sort Method: quicksort  Memory: 25kB
               Worker 1:  Sort Method: quicksort  Memory: 25kB
               ->  Parallel Index Only Scan using readings_recorded_at_idx on readings (actual time=3.526..14.191 rows=33333 loops=3)
                     Heap Fetches: 0
                     Storage Index Read Requests: 1
                     Storage Index Read Execution Time: 7.232 ms
                     Storage Index Read Ops: 1
                     Storage Index Rows Scanned: 33333
```

Without merge scan, the query reads all 100,000 rows and sorts them to find the newest 1000. The planner splits that work across parallel workers. Turn merge scan back on:

```sql
SET yb_max_merge_scan_streams = 64;
```

### Read a range in order

Merge scan also returns a range in order without a LIMIT:

```sql
EXPLAIN (ANALYZE, COSTS off)
SELECT recorded_at, value
FROM readings
WHERE recorded_at >= '2026-02-01' AND recorded_at < '2026-02-02'
ORDER BY recorded_at;
```

```output
 Index Only Scan using readings_recorded_at_idx on readings (actual time=1.048..1.338 rows=1440 loops=1)
   Index Cond: ((recorded_at >= '2026-02-01 00:00:00+00'::timestamp with time zone) AND (recorded_at < '2026-02-02 00:00:00+00'::timestamp with time zone) AND (((yb_hash_code(recorded_at) % 3)) = ANY ('{0,1,2}'::integer[])))
   Merge Sort Key: recorded_at
   Merge Stream Key: (yb_hash_code(recorded_at) % 3)
   Merge Streams: 3
   Heap Fetches: 0
 Planning Time: 2.812 ms
 Execution Time: 1.584 ms
 Peak Memory Usage: 64 kB
```

### Look up a row by value

The same index serves equality lookups. The planner computes the bucket for the value and adds it to the index condition, so the lookup reads one bucket:

```sql
EXPLAIN (COSTS off)
SELECT device_id, value
FROM readings
WHERE recorded_at = '2026-02-01 12:00:00+00';
```

```output
 Index Only Scan using readings_recorded_at_idx on readings
   Index Cond: ((((yb_hash_code(recorded_at) % 3)) = (yb_hash_code('2026-02-01 12:00:00+00'::timestamp with time zone) % 3)) AND (recorded_at = '2026-02-01 12:00:00+00'::timestamp with time zone))
```

With `yb_enable_derived_equalities` off, the index condition has only `recorded_at`, and the lookup reads every bucket:

```output
 Index Only Scan using readings_recorded_at_idx on readings
   Index Cond: (recorded_at = '2026-02-01 12:00:00+00'::timestamp with time zone)
```

### Use a bucket column in a primary key

A primary key uses a stored generated bucket column. In this table, the bucket is computed from both key columns that follow it, so the key stays unique:

```sql
CREATE TABLE device_events (
    device_id   int NOT NULL,
    recorded_at timestamptz NOT NULL,
    payload     text,
    bucket      int GENERATED ALWAYS AS (yb_hash_code(device_id, recorded_at) % 3) STORED,
    PRIMARY KEY (bucket ASC, recorded_at ASC, device_id ASC)
) SPLIT AT VALUES ((1), (2));
```

A lookup by the full key reads one bucket:

```sql
EXPLAIN (COSTS off)
SELECT payload
FROM device_events
WHERE device_id = 42 AND recorded_at = '2026-02-01 12:00:00+00';
```

```output
 Index Scan using device_events_pkey on device_events
   Index Cond: ((bucket = (yb_hash_code(42, '2026-02-01 12:00:00+00'::timestamp with time zone) % 3)) AND (recorded_at = '2026-02-01 12:00:00+00'::timestamp with time zone) AND (device_id = 42))
```

The latest events come from a merge scan over the primary key:

```sql
EXPLAIN (COSTS off)
SELECT device_id, recorded_at, payload
FROM device_events
ORDER BY recorded_at DESC
LIMIT 100;
```

```output
 Limit
   ->  Index Scan Backward using device_events_pkey on device_events
         Index Cond: (bucket = ANY ('{0,1,2}'::integer[]))
         Merge Sort Key: recorded_at DESC
         Merge Stream Key: bucket
         Merge Streams: 3
```

## Troubleshooting

### The plan has a Sort node instead of a merge scan

First check the general causes in [Merge scan troubleshooting](../../../architecture/query-layer/merge-scan/#troubleshooting). Then make sure that:

- `yb_enable_derived_saops` is `true`.
- The bucket is `yb_hash_code(...) % <positive integer constant>`, defined as an index expression or a stored generated column.
- A generated bucket column is declared as `int`.
- The query orders by the columns that follow the bucket column in the index, not by the bucket column itself.
- Statistics are current. Run ANALYZE after you create an expression index, because only ANALYZE collects statistics for the index expression.

### A point lookup reads every bucket

If the index condition for an equality lookup doesn't include the bucket, make sure that:

- `yb_enable_derived_equalities` is `true`.
- The bucket is an index expression or a stored generated column, not a column filled by a DEFAULT expression.
- The value has the same type as the column. The planner resolves some type differences between the value and the column, but not all. For example, if `id = 10` on a `bigint` column reads every bucket, try `id = 10::bigint`. Check parameters from your driver too: some drivers send an application `int` as `integer` even when the column is `bigint`.

## Limitations

- The planner derives bucket conditions only for `yb_hash_code()` modulo a positive integer constant. Issue {{<issue 31072>}} tracks deriving conditions for other low-cardinality columns.
- Merge scan isn't used when a generated bucket column is `smallint` or `bigint` (issue {{<issue 34997>}}).
- Merge scan isn't used when the query orders by the bucket expression itself.
- The limitations of merge scan apply. See [When the planner doesn't use merge scan](../../../architecture/query-layer/merge-scan/#when-the-planner-doesn-t-use-merge-scan).

## Learn more

- [Avoiding hotspots](../hot-shards-ysql/)
- [Merge scan](../../../architecture/query-layer/merge-scan/)
- [yb_hash_code()](../../../api/ysql/exprs/func_yb_hash_code/)
- [Enable cost-based optimizer](../../../best-practices-operations/ysql-yb-enable-cbo/)
- [Analyze queries with EXPLAIN](../../../launch-and-manage/monitor-and-alert/query-tuning/explain-analyze/)
