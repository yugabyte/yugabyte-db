---
title: Global ordering by time
headerTitle: Global ordering by time
linkTitle: Global ordering by time
description: Distribute your time-ordered data and retrieve data efficiently
headcontent: Distribute time-ordered data and retrieve data efficiently
tags:
  other: ysql
menu:
  stable_develop:
    identifier: timeseries-global-ordering
    parent: common-patterns-timeseries
    weight: 100
type: docs
---

Learn how to distribute your entire time-ordered dataset across tablets and retrieve data efficiently. This page starts with a table ordered only by time, shows why it concentrates load on one tablet, and then spreads the data with a bucket column while keeping it in time order.

## Setup

{{<cluster-setup-tabs-new>}}

## Timestamp-based distribution

Consider a speed metrics tracking system that tracks the data from the speed sensor of many cars.

Create a table with an example schema as follows:

```sql
CREATE TABLE global_order1 (
    ts timestamp, /* time at which the event was generated */
    car varchar, /* name of the car */
    speed int, /* speed of your car */
    PRIMARY KEY(ts ASC)
);
```

The `global_order1` table stores the speed data points of different cars as they arrive in the system.

Insert some sample data into the table as follows:

```sql
INSERT INTO global_order1 (ts, car, speed)
        (SELECT '2023-07-01 00:00:00'::timestamp + make_interval(secs=>id),
            'car-' || ceil(random()*2), ceil(random()*60)
            FROM generate_series(1,100) AS id);
```

Retrieve some data from the table as follows:

```sql
SELECT * FROM global_order1;
```

```output
         ts          |  car  | speed
---------------------+-------+-------
 2023-07-01 00:00:01 | car-1 |    50
 2023-07-01 00:00:02 | car-2 |    25
 2023-07-01 00:00:03 | car-1 |    39
 2023-07-01 00:00:04 | car-1 |    49
 2023-07-01 00:00:05 | car-2 |     3
 2023-07-01 00:00:06 | car-2 |    22
 2023-07-01 00:00:07 | car-2 |    25
 2023-07-01 00:00:08 | car-1 |    58
 2023-07-01 00:00:09 | car-2 |    55
```

Notice how the data is automatically ordered by time. This is because the table is set to be sorted on the `ts` by `PRIMARY KEY(ts ASC)`. This ensures that the data is sorted and all nearby data resides in the same tablet. This order makes it efficient for range queries to retrieve all data within a specific time range. For example:

```sql
SELECT * FROM global_order1 WHERE ts > '2023-07-01 00:01:00' AND ts < '2023-07-01 00:01:05';
```

```output
         ts          |  car  | speed
---------------------+-------+-------
 2023-07-01 00:01:01 | car-1 |    21
 2023-07-01 00:01:02 | car-2 |    58
 2023-07-01 00:01:03 | car-1 |    57
 2023-07-01 00:01:04 | car-2 |    60
```

As the amount of data grows, the tablet splits and half moves to a different tablet, ensuring scalability. However, each new row has the latest timestamp so far, so every insert goes to the one tablet that holds the newest data, and so do queries for recent data. That tablet becomes a [hot shard](../../../hot-shards-ysql/#ever-increasing-keys), no matter how many tablets the table has.

## Bucket-based distribution

To distribute ordered data across tablets, add a bucket column and make it the first column of the primary key. This is a [bucket-based index](../../../bucket-based-index-ysql/) on the primary key. The bucket is computed from `ts`, so each row is assigned to one of three buckets, and the table is presplit so that each bucket has its own tablet:

```sql
CREATE TABLE global_order2 (
    ts timestamp,  /* time at which the event was generated */
    car varchar,   /* name of the car */
    speed int,     /* speed of your car */
    bucketid int GENERATED ALWAYS AS (yb_hash_code(ts) % 3) STORED,
    PRIMARY KEY (bucketid ASC, ts ASC)
) SPLIT AT VALUES ((1), (2));
```

Add the same data to the new table as follows:

```sql
INSERT INTO global_order2 (ts, car, speed)
        (SELECT '2023-07-01 00:00:00'::timestamp + make_interval(secs=>id),
            'car-' || ceil(random()*2), ceil(random()*60)
            FROM generate_series(1,100) AS id);
```

The database computes `bucketid` for each row, so you don't insert it. The rows are spread across the three buckets:

```sql
SELECT bucketid, count(*) FROM global_order2 GROUP BY bucketid ORDER BY bucketid;
```

```output
 bucketid | count
----------+-------
        0 |    28
        1 |    28
        2 |    44
```

Within each bucket, the rows are ordered by `ts`. A query without ORDER BY returns them bucket by bucket, so the result isn't in time order:

```sql
SELECT * FROM global_order2 LIMIT 6;
```

```output
         ts          |  car  | speed | bucketid
---------------------+-------+-------+----------
 2023-07-01 00:00:06 | car-1 |    57 |        0
 2023-07-01 00:00:07 | car-2 |    54 |        0
 2023-07-01 00:00:10 | car-1 |    11 |        0
 2023-07-01 00:00:12 | car-1 |    44 |        0
 2023-07-01 00:00:13 | car-2 |    40 |        0
 2023-07-01 00:00:14 | car-1 |    30 |        0
```

Add ORDER BY to get the rows in time order. You don't need to list the buckets in the query. For example, get the five most recent rows:

```sql
SELECT * FROM global_order2 ORDER BY ts DESC LIMIT 5;
```

```output
         ts          |  car  | speed | bucketid
---------------------+-------+-------+----------
 2023-07-01 00:01:40 | car-1 |    10 |        1
 2023-07-01 00:01:39 | car-2 |    40 |        1
 2023-07-01 00:01:38 | car-2 |     6 |        2
 2023-07-01 00:01:37 | car-2 |    38 |        0
 2023-07-01 00:01:36 | car-1 |    54 |        2
```

The query plan shows that the database read each bucket in order and merged the results, without a sort:

```sql
EXPLAIN (ANALYZE, COSTS off) SELECT * FROM global_order2 ORDER BY ts DESC LIMIT 5;
```

```sql{.nocopy}
 Limit (actual time=0.616..0.618 rows=5 loops=1)
   ->  Index Scan Backward using global_order2_pkey on global_order2 (actual time=0.615..0.617 rows=5 loops=1)
         Index Cond: (bucketid = ANY ('{0,1,2}'::integer[]))
         Merge Sort Key: ts DESC
         Merge Stream Key: bucketid
         Merge Streams: 3
 Planning Time: 0.023 ms
 Execution Time: 0.634 ms
 Peak Memory Usage: 72 kB
```

## Learn more

- [Bucket-based indexes](../../../bucket-based-index-ysql/)
- [Avoiding hotspots](../../../hot-shards-ysql/)
- [Merge scan](../../../../../architecture/query-layer/merge-scan/)
