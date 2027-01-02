---
title: Distributed job queue data model
headerTitle: Distributed job queue data model
linkTitle: Job queue
description: Explore the Job queue data model
headcontent: Understand how to design a distributed job queue
tags:
  other: ysql
menu:
  stable_develop:
    identifier: common-patterns-jobqueue
    parent: common-patterns
    weight: 300
type: docs
---

Designing a distributed job queue is essential for managing and executing tasks across multiple systems efficiently. By leveraging YugabyteDB's fault tolerance, high availability, and horizontal scalability, you can build a job queue that ensures reliable task processing, even in complex, multi-node systems.

Common use cases for job queues include the following:

- Background processing - Offload time-consuming tasks, such as sending emails, image processing, or report generation, from the main application flow.
- Task scheduling - Schedule jobs to be executed at a specific time or interval, such as nightly backups, batch processing, or periodic data cleanups.
- Distributed task execution - Run tasks across multiple machines or services in a distributed environment. Examples include data processing pipelines, distributed computation, or microservices communication.
- Error handling and retries - Automatically retry failed jobs or move them to a dead-letter queue for later inspection and resolution.

From background task execution to parallel processing and error handling, creating a distributed job queue helps streamline and distribute workflows, and improves the overall resilience of your system. With careful design and implementation, your job queue can scale with your application, ensuring smooth, uninterrupted operation.

This guide describes how to create a scalable and fault-tolerant job processing system, and covers design considerations, use cases, and best practices to help you build robust job queues for your applications.

## Setup

<!-- begin: nav tabs -->
{{<nav/tabs list="local,anywhere,cloud" active="local"/>}}

{{<nav/panels>}}
{{<nav/panel name="local" active="true">}}
<!-- local cluster setup instructions -->
{{<setup/local numnodes="3" rf="3">}}
{{</nav/panel>}}

{{<nav/panel name="anywhere">}} {{<setup/anywhere>}} {{</nav/panel>}}
{{<nav/panel name="cloud">}} {{<setup/cloud>}} {{</nav/panel>}}
{{</nav/panels>}}
<!-- end: nav tabs -->

## Schema design

You need to store the information about the jobs. Each job will have its own ID, creation timestamp, current state (for example, Queued, Running, Completed), and associated data.

For this exercise, completed jobs are kept in the queue, marked with a status of `Success`, `Failed`, or `Canceled`. To store the status of the job, use an enum. To ensure that the job is automatically queued when it is added to the table, set the default value of the status column to be  `Queued`.

{{<note>}}
The job data itself will be distributed based on the `ID` of the job.
{{</note>}}

You need to be able to get the head of the queue efficiently. To do this, you need to ensure you can retrieve the earliest inserted job based on the create timestamp efficiently.

Later, you'll create an index on the create timestamp. Every new job has the latest timestamp, so a plain range index on it would send every insert to the same tablet. To spread the inserts, you'll make it a bucket-based index.

{{<tip>}}
For more information on avoiding hot spots on an index of increasing values, see [Bucket-based indexes](../../bucket-based-index-ysql/).
{{</tip>}}

```sql
-- Helper enum
CREATE TYPE JobStatus AS ENUM ('Queued','Running','Canceled','Failed','Success');

CREATE TABLE jobs (
  id BIGINT,
  create_ts TIMESTAMP DEFAULT CURRENT_TIMESTAMP,
  status JobStatus DEFAULT 'Queued',
  data TEXT,

  PRIMARY KEY (id)
);
```

## Dummy data

For illustration, add a million jobs into the table.

```sql
INSERT INTO Jobs(id, create_ts, data)
 SELECT n, now() - make_interval(mins=>1000000-n, secs=>EXTRACT (SECONDS FROM now())), 'iteminfo-' || n FROM generate_series(1, 1000000) n;
```

The inserted data looks like the following:

```caddyfile{.nocopy}
   id   |      create_ts      | status |      data
--------+---------------------+--------+-----------------
   4443 | 2025-01-10 22:08:00 | Queued | iteminfo-4443
  17195 | 2025-01-19 18:40:00 | Queued | iteminfo-17195
  22363 | 2025-01-23 08:48:00 | Queued | iteminfo-22363
 102397 | 2025-03-19 22:42:00 | Queued | iteminfo-102397
 148060 | 2025-04-20 15:45:00 | Queued | iteminfo-148060
```

## Retrieve the head of the queue

To begin processing the jobs in sequence, you need to identify the earliest inserted item. This is essentially the head of the queue – the top element when the queue jobs are sorted by `create_ts`. To do this, you need an index in ascending order of `create_ts`. Additionally, you only want to retrieve the queued jobs that have yet to be processed.

Create a bucket-based index on `status` and `create_ts`. The first key column assigns each job to one of four buckets by the hash of its ID, and `SPLIT AT VALUES` gives each bucket its own tablet:

```sql
CREATE INDEX idx ON jobs ((yb_hash_code(id) % 4) ASC, status, create_ts ASC) INCLUDE (id)
    SPLIT AT VALUES ((1), (2), (3));
```

{{<note>}}
The `id` column is added in the INCLUDE clause so that you can fetch it with an Index-Only scan (without making a trip to the Jobs table).
{{</note>}}

New jobs are spread across the four buckets, and within each bucket the queued jobs are ordered by `create_ts`. The query planner reads the four buckets in order and merges them, so a query for the earliest queued job doesn't need to list the buckets or sort. Create a view for the queue:

```sql
CREATE OR REPLACE VIEW jobqueue AS
    SELECT id, create_ts FROM jobs WHERE status = 'Queued' ORDER BY create_ts ASC;
```

Using the `jobqueue` view, you can retrieve the unprocessed jobs in the required order as follows:

```sql
select * from jobqueue limit 5;
```

```caddyfile{.nocopy}
 id |      create_ts
----+---------------------
  1 | 2025-01-07 20:06:00
  2 | 2025-01-07 20:07:00
  3 | 2025-01-07 20:08:00
  4 | 2025-01-07 20:09:00
  5 | 2025-01-07 20:10:00
```

The query plan for the head of the queue shows a merge scan over the four buckets, with no sort:

```sql
EXPLAIN (ANALYZE, COSTS off) SELECT * FROM jobqueue LIMIT 1;
```

```sql{.nocopy}
 Limit (actual time=0.717..0.717 rows=1 loops=1)
   ->  Index Only Scan using idx on jobs (actual time=0.716..0.716 rows=1 loops=1)
         Index Cond: ((status = 'Queued'::jobstatus) AND (((yb_hash_code(id) % 4)) = ANY ('{0,1,2,3}'::integer[])))
         Merge Sort Key: jobs.create_ts
         Merge Stream Key: (yb_hash_code(jobs.id) % 4), jobs.status
         Merge Streams: 4
         Heap Fetches: 0
 Planning Time: 0.051 ms
 Execution Time: 0.739 ms
 Peak Memory Usage: 64 kB
```

## Fetch jobs from the queue

You now have a mechanism to fetch jobs from the queue in a distributed, correct, and first-in-first-out (FIFO) manner.

To do this, want to pick the first item in the queue and quickly mark it as selected so that other workers accessing the queue won't process that particular item.

In YugabyteDB, individual statements are transactional, so you just need to select one item, mark it as Running in one statement, and return the selected id. For this, you can use the following:

```plpgsql
UPDATE Jobs SET status = 'Running'
WHERE id = (SELECT id FROM jobqueue FOR UPDATE SKIP LOCKED LIMIT 1)
RETURNING id;
```

This selects the item to be picked, quickly marks it as Running, and returns the item id.

{{<note>}}
During execution, the row is temporarily locked so other workers don't pick it. To avoid contention when other workers try to pick the row, YugabyteDB supports FOR UPDATE SKIP LOCKED. This lets other worker threads quickly skip over the temporarily locked row, instead of being blocked.
{{</note>}}

## Tombstone problem

Over a period of time, the queue could become slower because of ordered deletes of the data. Although YugabyteDB has optimizations to identify this scenario and automatically trigger smart compaction, it is advisable to store the timestamp of the last processed job and give it as a hint to the executor to retrieve the head of the queue.

```sql
select * from jobqueue where create_ts > '2025-01-10 22:08:00' limit 1;
```

{{<tip>}}
To understand the tombstone problem, see [The Curious Case of the Ever-Increasing Tombstones](https://www.yugabyte.com/blog/keep-tombstones-data-markers-slowing-scan-performance/#houston-we-have-a-problem).
{{</tip>}}

## Learn more

[How to Build a Robust Distributed FIFO Job Queue](https://www.yugabyte.com/blog/distributed-fifo-job-queue/)
