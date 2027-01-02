---
title: Avoiding hotspots in YugabyteDB
headertitle: Avoiding hotspots
linkTitle: Hot shards
tags:
  other: ysql
menu:
  stable_develop:
    identifier: data-modeling-hot-shard
    parent: data-modeling
    weight: 300
type: docs
---

A hot shard is a tablet that receives a disproportionate share of the traffic, so the node that hosts it becomes a bottleneck while the rest of the cluster sits idle. The result is higher latency, lower throughput, and in severe cases, failures on that node.

Hot shards come from a mismatch between how data is distributed and how it's accessed. The two most common causes are:

- **Ever-increasing keys.** When the leading key column is a timestamp or a sequence, every new row has the highest value so far, and every insert goes to the tablet that holds the end of the range. Queries for the most recent rows go to that same tablet.
- **Popular values.** When many queries look up the same value, such as one zip code, they all go to the tablet that holds that value.

Both apply to tables and indexes alike. Choose primary keys and index columns with your insert and query patterns in mind.

The following examples show each problem and how to fix it.

<!-- begin: nav tabs -->
{{<nav/tabs list="local,anywhere" active="local" repeatedTabs="true"/>}}

{{<nav/panels>}}
{{<nav/panel name="local" active="true">}}
<!-- local cluster setup instructions -->
{{<setup/local>}}
{{</nav/panel>}}

{{<nav/panel name="anywhere">}} {{<setup/anywhere>}} {{</nav/panel>}}
{{</nav/panels>}}
<!-- end: nav tabs -->

For illustration, create a census table as follows.

```sql
CREATE TABLE census(
   id int,
   name varchar(255),
   age int,
   zipcode int,
   employed boolean,
   PRIMARY KEY(id ASC)
)
```

<details> <summary>Add some data to the table as follows.</summary>

```sql
INSERT INTO public.census ( id,name,age,zipcode,employed ) VALUES
  (1,'Zachary',55,94085,True),    (2,'James',56,94085,False),    (3,'Kimberly',50,94084,False),
  (4,'Edward',56,94085,True),     (5,'Barry',56,94084,False),    (6,'Tyler',45,94084,False),
  (7,'Nancy',47,94085,False),     (8,'Sarah',52,94084,True),     (9,'Nancy',59,94084,False),
  (10,'Diane',51,94083,False),    (11,'Ashley',42,94083,False),  (12,'Jacqueline',58,94085,False),
  (13,'Benjamin',49,94084,False), (14,'James',48,94083,False),   (15,'Ann',43,94083,False),
  (16,'Aimee',47,94085,True),     (17,'Michael',49,94085,False), (18,'Rebecca',40,94085,False),
  (19,'Kevin',45,94085,True),     (20,'James',45,94084,False),   (21,'Sandra',60,94085,False),
  (22,'Kathleen',40,94085,True),  (23,'William',42,94084,False), (24,'James',42,94083,False),
  (25,'Tyler',50,94085,False),    (26,'James',49,94085,True),    (27,'Kathleen',55,94083,True),
  (28,'Zachary',55,94083,True),   (29,'Rebecca',41,94085,True),  (30,'Jacqueline',49,94085,False),
  (31,'Diane',48,94083,False),    (32,'Sarah',53,94085,True),    (33,'Rebecca',55,94083,True),
  (34,'William',47,94085,False),  (35,'William',60,94085,True),  (36,'Sarah',53,94085,False),
  (37,'Ashley',47,94084,True),    (38,'Ashley',54,94084,False),  (39,'Benjamin',42,94083,False),
  (40,'Tyler',47,94085,True),     (41,'Michael',42,94084,False), (42,'Diane',50,94084,False),
  (43,'Nancy',51,94085,False),    (44,'Rebecca',56,94085,False), (45,'Tyler',41,94085,True);
```

</details>

## Ever-increasing keys

The census table's primary key is `id ASC`. If new rows get increasing IDs, from a sequence for example, every insert goes to the tablet that holds the highest IDs. That tablet also serves every query for the most recent rows. An index on a column that records insert time has the same problem.

Hash sharding the column spreads the inserts, but the rows are no longer stored in order, so a query for the newest rows has to read every row and sort them.

A [bucket-based index](../bucket-based-index-ysql/) fixes both. It puts a bucket column, `yb_hash_code(column) % N`, in front of the ordered column, so inserts spread across N tablets. To find the newest rows, the planner reads each bucket in order and merges the results, so the reads are spread across the same N tablets and don't need a sort.

For the census table, the following key spreads new IDs across three tablets:

```sql{.nocopy}
CREATE TABLE census(
   id int,
   name varchar(255),
   age int,
   zipcode int,
   employed boolean,
   bucket int GENERATED ALWAYS AS (yb_hash_code(id) % 3) STORED,
   PRIMARY KEY(bucket ASC, id ASC)
) SPLIT AT VALUES ((1), (2));
```

A query such as `SELECT * FROM census ORDER BY id DESC LIMIT 10` doesn't change, and still returns rows in `id` order.

{{<tip title="Remember">}}
For a column whose values increase with each insert, use a bucket-based index to spread both the inserts and the reads of recent rows.
{{</tip>}}

## Popular values

Consider a scenario where you want to look up people with a specific name, say `Michael` in `94085`. For this, a good index would be the following:

```sql
create index idx_zip3 on census(zipcode ASC, name ASC) include(id);
```

The query would be as follows:

```sql
select id from census where zipcode=94085 AND name='Michael';
```

This results in an output similar to the following:

```yaml{.nocopy}
 id
----
 17
(1 row)
```

Now suppose that zip code 94085 becomes very popular and the target of many queries (say there was an election or a disaster in that area). The index is ordered by `zipcode`, so everyone in 94085 is stored in the same tablet, and all of those queries read from that one tablet. That tablet has become hot.

There are three ways to spread those reads. Which one fits depends on which columns your queries supply.

### Change the order of columns

If queries always supply both the zip code and the name, distribute the index on name instead of zip code:

```sql
drop index if exists idx_zip3;
create index idx_zip3 on census(name ASC, zipcode ASC) include(id);
```

The index is now ordered on name first, and then on zip code. When many queries have the same zip code, they're handled by different tablets, because the names being looked up are different and are stored on different tablets.

{{<tip title="Remember">}}
Consider swapping the order of columns to avoid hot shards.
{{</tip>}}

### Add columns to the hash key

Suppose you choose to distribute your index based on hash sharding so that all citizens in the same zip code are located in the same tablet. Your index might look like the following:

```sql{.nocopy}
create index idx_zip4 on census(zipcode HASH, name ASC) include(id);
```

Now when you look up a specific person in a certain zip code (say, `zipcode=94085 AND name='Michael'`), the lookup is made on just one node. But this node could become hot if there are too many lookups for that zip code.

To fix this, add `name` into the sharding part of the index as follows:

```sql
create index idx_zip4 on census((zipcode,name) HASH) include(id);
```

Now the index data for the same zip code is distributed across multiple tablets, as the `name` column is also part of the sharding scheme. This index serves only queries that supply both the zip code and the name.

{{<tip title="Remember">}}
In the case of hash sharding, consider adding more columns to the sharding part to avoid hot shards.
{{</tip>}}

### Put a bucket in front of the popular column

If queries supply only the zip code, or need the people in a zip code in name order, neither of the previous indexes helps. Instead, put a bucket column in front of the zip code:

```sql
create index idx_zip5 on census((yb_hash_code(id) % 3) ASC, zipcode ASC, name ASC) include(id)
  split at values ((1), (2));
```

The people in each zip code are now spread across three tablets. When the planner uses this index, a query for one zip code reads its share from each tablet and merges the results, so a query such as the following still returns rows in name order without a sort:

```sql
select id, name from census where zipcode=94085 order by name limit 5;
```

A query that supplies both the zip code and the name also uses this index.

The trade-off is that every query for a zip code now reads from all three tablets instead of one. Choose enough buckets to spread the load, and no more. For details, see [Bucket-based indexes](../bucket-based-index-ysql/).

{{<tip title="Remember">}}
To spread reads of a popular value and keep them in order, put a bucket column in front of it.
{{</tip>}}
