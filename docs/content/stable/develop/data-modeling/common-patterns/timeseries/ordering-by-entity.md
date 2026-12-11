---
title: Order by time per entity
headerTitle: Order by time per entity
linkTitle: Ordering by time per entity
description: Keep each entity's data together in time order, and spread a busy entity across tablets with buckets
headcontent: Keep entity data together in a time series data model
tags:
  other: ysql
menu:
  stable_develop:
    identifier: timeseries-entity-ordering
    parent: common-patterns-timeseries
    weight: 200
type: docs
---

In a time series data model, to enforce that all data for an entity stays together while maintaining the timestamp-based ordering, you have to distribute the data by the entity and order it by time.

The following sections describe how to order by entity, and how to spread the data of an entity that is too busy for one tablet.

## Setup

{{<explore-setup-multinode-new>}}

## Ordering per entity

Consider a speed metrics tracking system that tracks the data from the speed sensor of many cars.

Create a table with an example schema as follows:

```sql
CREATE TABLE entity_order1 (
    ts timestamp,/* time at which the event was generated */
    car varchar, /* name of the car */
    speed int,   /* speed of your car */
    PRIMARY KEY(car HASH, ts ASC)
) SPLIT INTO 3 TABLETS;
```

{{<note>}}The table is explicitly split into three tablets to better view the tablet information in the following examples.{{</note>}}

When you insert data, it is distributed on the value of `yb_hash_code(car)`, but within a car the data is ordered by timestamp.

Insert data into the table as follows:

```sql
INSERT INTO entity_order1 (ts, car, speed)
        (SELECT '2023-07-01 00:00:00'::timestamp + make_interval(secs=>id),
            'car-' || ceil(random()*2), ceil(random()*60)
            FROM generate_series(1,100) AS id);
```

Retrieve some data from the table as follows:

```sql
SELECT * FROM entity_order1 WHERE car = 'car-1' ;
```

```output
         ts          |  car  | speed
---------------------+-------+-------
 2023-07-01 00:00:01 | car-1 |    22
 2023-07-01 00:00:03 | car-1 |    43
 2023-07-01 00:00:04 | car-1 |    11
 2023-07-01 00:00:07 | car-1 |    39
 2023-07-01 00:00:08 | car-1 |    21
 2023-07-01 00:00:14 | car-1 |     5
 2023-07-01 00:00:15 | car-1 |    31
 2023-07-01 00:00:16 | car-1 |    21
 2023-07-01 00:00:18 | car-1 |    14
 2023-07-01 00:00:19 | car-1 |    46
 2023-07-01 00:00:20 | car-1 |     4
```

The data for `car-1` is automatically sorted without explicitly asking for ordering. In addition, all the data for a specific car (`car-1` in this case) will be located in the same tablet because you have defined the data to be distributed on the hash of `car` (`PRIMARY KEY(car HASH, ts ASC)`).

Distributing the data by the entity (`car`) and ordering the data by timestamp for each entity solves the problem of keeping data together for an entity and at the same time maintains a global distribution across different entities across the different tablets. With many entities, this is usually the right design.

However, every insert and query for one car goes to the one tablet that holds that car. If a single car receives more inserts or reads than one tablet can handle, that tablet becomes a [hot shard](../../../hot-shards-ysql/).

## Bucket-based distribution

When a single entity is too busy for one tablet, spread its data with bucket-based distribution.

Bucketing splits each car's data across several tablets while keeping it ordered by time. Add a bucket column computed from `ts`, and make it the first column of the primary key, followed by `car` and `ts`. This is a [bucket-based index](../../../bucket-based-index-ysql/) on the primary key, presplit so that each of the three buckets has its own tablet:

```sql
CREATE TABLE entity_order2 (
    ts timestamp,  /* time at which the event was generated */
    car varchar,   /* name of the car */
    speed int,     /* speed of your car */
    bucketid int GENERATED ALWAYS AS (yb_hash_code(ts) % 3) STORED,
    PRIMARY KEY (bucketid ASC, car ASC, ts ASC)
) SPLIT AT VALUES ((1), (2));
```

Add the same data to the new table as follows:

```sql
INSERT INTO entity_order2 (ts, car, speed)
        (SELECT '2023-07-01 00:00:00'::timestamp + make_interval(secs=>id),
            'car-' || ceil(random()*2), ceil(random()*60)
            FROM generate_series(1,100) AS id);
```

The database computes `bucketid` for each row, so you don't insert it. The data for `car-1` is now spread across all three buckets:

```sql
SELECT bucketid, count(*) FROM entity_order2 WHERE car = 'car-1' GROUP BY bucketid ORDER BY bucketid;
```

```output
 bucketid | count
----------+-------
        0 |    14
        1 |    14
        2 |    23
```

Within each bucket, a car's rows are ordered by `ts`, so a query without ORDER BY returns them bucket by bucket:

```sql
SELECT * FROM entity_order2 WHERE car = 'car-1' LIMIT 7;
```

```output
         ts          |  car  | speed | bucketid
---------------------+-------+-------+----------
 2023-07-01 00:00:06 | car-1 |    53 |        0
 2023-07-01 00:00:07 | car-1 |     3 |        0
 2023-07-01 00:00:13 | car-1 |    28 |        0
 2023-07-01 00:00:14 | car-1 |    40 |        0
 2023-07-01 00:00:34 | car-1 |    49 |        0
 2023-07-01 00:00:45 | car-1 |     4 |        0
 2023-07-01 00:00:50 | car-1 |    29 |        0
```

Add ORDER BY to get the car's rows in time order. You don't need to list the buckets in the query:

```sql
SELECT * FROM entity_order2 WHERE car = 'car-1' ORDER BY ts LIMIT 7;
```

```output
         ts          |  car  | speed | bucketid
---------------------+-------+-------+----------
 2023-07-01 00:00:03 | car-1 |    17 |        1
 2023-07-01 00:00:05 | car-1 |    14 |        2
 2023-07-01 00:00:06 | car-1 |    53 |        0
 2023-07-01 00:00:07 | car-1 |     3 |        0
 2023-07-01 00:00:08 | car-1 |    25 |        1
 2023-07-01 00:00:09 | car-1 |     3 |        1
 2023-07-01 00:00:13 | car-1 |    28 |        0
```

The query plan shows that the database read the car's rows from each bucket in order and merged them, without a sort:

```sql
EXPLAIN (ANALYZE, COSTS off) SELECT * FROM entity_order2 WHERE car = 'car-1' ORDER BY ts LIMIT 7;
```

```sql{.nocopy}
 Limit (actual time=0.663..0.666 rows=7 loops=1)
   ->  Index Scan using entity_order2_pkey on entity_order2 (actual time=0.662..0.664 rows=7 loops=1)
         Index Cond: (((car)::text = 'car-1'::text) AND (bucketid = ANY ('{0,1,2}'::integer[])))
         Merge Sort Key: ts
         Merge Stream Key: bucketid, car
         Merge Streams: 3
 Planning Time: 0.051 ms
 Execution Time: 0.711 ms
 Peak Memory Usage: 72 kB
```

The trade-off is that every query for one car now reads from all three tablets instead of one. Use bucket-based distribution when the load of a single entity is the bottleneck, not as the default for entity data.

## Learn more

- [Bucket-based indexes](../../../bucket-based-index-ysql/)
- [Avoiding hotspots](../../../hot-shards-ysql/)
- [Merge scan](../../../../../architecture/query-layer/merge-scan/)
