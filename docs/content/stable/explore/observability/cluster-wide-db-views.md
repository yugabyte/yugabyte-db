---
title: Cluster-wide database views
headerTitle: Cluster-wide database views
linkTitle: Cluster-wide views
description: Query per-node statistics views across every live tablet server from a single YSQL session.
headcontent: Query cluster-wide counterparts of per-node statistics views
menu:
  stable:
    identifier: cluster-wide-db-views
    parent: explore-observability
    weight: 295
type: docs
---

YugabyteDB's statistics and monitoring views are per node. [`pg_stat_activity`](../pg-stat-activity/) shows the backends on the node you happen to be connected to, [`pg_stat_statements`](../../../launch-and-manage/monitor-and-alert/query-tuning/pg-stat-statements/) accumulates counters for queries that ran on that node, and [Active Session History](../active-session-history/) samples only that node's sessions. Answering a cluster-wide question ("which node is running the slowest query right now?", "how many total calls has this statement taken across the cluster?") has meant connecting to every node in turn and stitching the results together by hand.

Cluster-wide database views remove that step. Each per-node view has a cluster-wide counterpart named `gv$<view_name>`, in `pg_catalog`, that returns the union of that view's rows from every live YB-TServer. A `server_uuid` column on each row identifies which node it came from, so a single session can aggregate, filter, and join across the whole cluster:

```plpgsql
SELECT server_uuid, count(*) AS active_backends
FROM gv$pg_stat_activity
WHERE state = 'active'
GROUP BY server_uuid;
```

Cluster-wide database views are {{<tags/feature/ga idea="2134">}} in v2026.2 and later. They are read-only, and they are built on [postgres_fdw](../../../additional-features/pg-extensions/extension-postgres-fdw/), so you query them with ordinary SQL: WHERE, GROUP BY, ORDER BY, joins, and subqueries all work.

When you query a cluster-wide database view, the planner expands it into one scan per live YB-TServer, each node runs the corresponding local view, and the coordinating node unions the results.

## Configuration and usage

- How to [enable cluster-wide database views](../../../launch-and-manage/monitor-and-alert/cluster-wide-db-views/#enable-cluster-wide-database-views)
- See [Monitor with Cluster-wide database views](../../../launch-and-manage/monitor-and-alert/cluster-wide-db-views/) for privileges, the default `gv$` views, and best practices
- Cluster-wide database views [limitations](../../../launch-and-manage/monitor-and-alert/cluster-wide-db-views/#limitations)

## Examples

{{% explore-setup-single-new %}}

Because these views are accessible via YSQL, run the examples using [ysqlsh](../../../api/ysqlsh/#starting-ysqlsh). Enable the feature in the session first:

```plpgsql
SET yb_enable_global_views = on;
```

### Busiest node

```plpgsql
SELECT server_uuid, count(*) AS active
FROM gv$pg_stat_activity
WHERE state = 'active' AND backend_type = 'client backend'
GROUP BY server_uuid
ORDER BY active DESC;
```

### Cluster-wide top statements

Fold each statement's per-node counters together:

```plpgsql
SELECT query,
       sum(calls) AS calls,
       sum(total_exec_time) AS total_exec_time
FROM gv$pg_stat_statements
GROUP BY queryid, query
ORDER BY total_exec_time DESC
LIMIT 10;
```

This returns one row per statement, not one row per statement per node. `server_uuid` is not in the GROUP BY, so the per-node counters for a statement that ran on three nodes are summed into a single row. A statement's `queryid` is a hash of its normalized parse tree, including the catalog OIDs of the objects it touches, and YugabyteDB's catalog is cluster-wide, so the same statement carries the same `queryid` on every node. Add `server_uuid` to the SELECT and GROUP BY when you want the per-node breakdown instead.

### Wait-event distribution

Wait-event distribution across the cluster over the last 10 minutes, from Active Session History:

```plpgsql
SELECT wait_event_component, wait_event, count(*) AS samples
FROM gv$yb_active_session_history
WHERE now() - sample_time <= interval '10 minutes'
GROUP BY wait_event_component, wait_event
ORDER BY samples DESC;
```

The predicate subtracts `sample_time` from `now()` so that each node can apply it. `now()` is evaluated once on the node you are connected to and sent to each node as a parameter, and subtracting two timestamps and comparing intervals can both be pushed down.

The more familiar form, `sample_time >= now() - interval '10 minutes'`, returns the same rows for hour, minute, and second intervals, but `timestamptz - interval` can't be pushed down (issue {{<issue 32085>}}). That filter runs on the node you are connected to, after every sample in every node's buffer has crossed the network. For day or month intervals, the two forms differ: the rewritten form compares elapsed time (1 day = 24 hours, 1 month = 30 days) rather than calendar days and months in the session time zone.

`EXPLAIN (ANALYZE, VERBOSE, COSTS OFF)` shows the difference. The following excerpts show one node's Foreign Scan from each plan on a three-node cluster.

With `sample_time >= now() - interval '10 minutes'`, each node returns every sample, including `sample_time`, and the local Filter discards the ones outside the window:

```output
->  Foreign Scan on pg_catalog."gv$yb_active_session_history" "gv$yb_active_session_history_2" (actual time=42.730..42.731 rows=0 loops=1)
      Output: "gv$yb_active_session_history_2".wait_event_component, "gv$yb_active_session_history_2".wait_event
      Filter: ("gv$yb_active_session_history_2".sample_time >= (now() - '00:10:00'::interval))
      Rows Removed by Filter: 20
      Remote SQL: SELECT sample_time, wait_event_component, wait_event FROM pg_catalog.yb_active_session_history_with_server_uuid
      Tablet Server: c0fd440945ba4f258377ba7dfb565bce
```

With `now() - sample_time <= interval '10 minutes'`, the filter is in the Remote SQL with `now()` sent as `$1`, `sample_time` is no longer fetched, and nothing is removed locally:

```output
->  Foreign Scan on pg_catalog."gv$yb_active_session_history" "gv$yb_active_session_history_2" (actual time=48.486..48.487 rows=0 loops=1)
      Output: "gv$yb_active_session_history_2".wait_event_component, "gv$yb_active_session_history_2".wait_event
      Remote Filter: ((now() - "gv$yb_active_session_history_2".sample_time) <= '00:10:00'::interval)
      Remote SQL: SELECT wait_event_component, wait_event FROM pg_catalog.yb_active_session_history_with_server_uuid WHERE ((($1::timestamp with time zone - sample_time) <= '00:10:00'::interval))
      Tablet Server: c0fd440945ba4f258377ba7dfb565bce
```

To keep these predicates on the node you are connected to, set [postgres_fdw.yb_enable_global_views_stable_func_pushdown](../../../launch-and-manage/monitor-and-alert/cluster-wide-db-views/#postgres-fdw-yb-enable-global-views-stable-func-pushdown) to `off`.

### Per-node aggregates

To count or aggregate per node, include `server_uuid` in the GROUP BY. Each node then runs the whole aggregate and returns only its groups. For example, Active Session History samples per node and wait event component:

```plpgsql
SELECT server_uuid, wait_event_component, count(*) AS samples
FROM gv$yb_active_session_history
GROUP BY server_uuid, wait_event_component;
```

```output
             server_uuid              | wait_event_component | samples
--------------------------------------+----------------------+---------
 b316cb29-8258-4963-8758-fcce0f856d82 | YSQL                 |       1
 b316cb29-8258-4963-8758-fcce0f856d82 | TServer              |      11
 c0fd4409-45ba-4f25-8377-ba7dfb565bce | TServer              |      18
 c0fd4409-45ba-4f25-8377-ba7dfb565bce | YSQL                 |       2
 e262f37f-de72-4d1e-9a20-fd2219174746 | YSQL                 |       3
 e262f37f-de72-4d1e-9a20-fd2219174746 | TServer              |       4
(6 rows)
```

`EXPLAIN (ANALYZE, VERBOSE, COSTS OFF)` shows the aggregate running on each node:

```output
 Append (actual time=69.847..212.976 rows=6 loops=1)
   ->  Foreign Scan (actual time=69.845..69.846 rows=2 loops=1)
         Output: "gv$yb_active_session_history_1".server_uuid, "gv$yb_active_session_history_1".wait_event_component, (count(*))
         Relations: Aggregate on (pg_catalog."gv$yb_active_session_history" "gv$yb_active_session_history_1")
         Remote SQL: SELECT server_uuid, wait_event_component, count(*) FROM pg_catalog.yb_active_session_history_with_server_uuid GROUP BY 1, 2
         Tablet Server: b316cb29825849638758fcce0f856d82
   ->  Foreign Scan (actual time=72.999..73.000 rows=2 loops=1)
         Output: "gv$yb_active_session_history_2".server_uuid, "gv$yb_active_session_history_2".wait_event_component, (count(*))
         Relations: Aggregate on (pg_catalog."gv$yb_active_session_history" "gv$yb_active_session_history_2")
         Remote SQL: SELECT server_uuid, wait_event_component, count(*) FROM pg_catalog.yb_active_session_history_with_server_uuid GROUP BY 1, 2
         Tablet Server: c0fd440945ba4f258377ba7dfb565bce
   ->  Foreign Scan (actual time=70.124..70.124 rows=2 loops=1)
         Output: "gv$yb_active_session_history_3".server_uuid, "gv$yb_active_session_history_3".wait_event_component, (count(*))
         Relations: Aggregate on (pg_catalog."gv$yb_active_session_history" "gv$yb_active_session_history_3")
         Remote SQL: SELECT server_uuid, wait_event_component, count(*) FROM pg_catalog.yb_active_session_history_with_server_uuid GROUP BY 1, 2
         Tablet Server: e262f37fde724d1e9a20fd2219174746
```

Each Foreign Scan reads `Relations: Aggregate on (...)`, its Remote SQL ends in GROUP BY, and it returns its node's groups (`rows=2`) instead of raw samples. The node you are connected to only appends the six group rows.

A GROUP BY without `server_uuid`, such as the one in [Cluster-wide top statements](#cluster-wide-top-statements), and an aggregate with no GROUP BY are evaluated on the node you are connected to.

### Terminated queries

Queries that were terminated anywhere in the cluster:

```plpgsql
SELECT server_uuid, databasename, query_text, termination_reason
FROM gv$yb_terminated_queries
ORDER BY query_start_time DESC
LIMIT 20;
```

## Learn more

- [Monitor with Cluster-wide database views](../../../launch-and-manage/monitor-and-alert/cluster-wide-db-views/)
- [Active Session History](../active-session-history/)
- [pg_stat_activity](../pg-stat-activity/)
- [pg_stat_statements](../../../launch-and-manage/monitor-and-alert/query-tuning/pg-stat-statements/)
- [postgres_fdw extension](../../../additional-features/pg-extensions/extension-postgres-fdw/)
- [YFTT: Cluster-Wide DB Observability Views](https://www.youtube.com/live/KYQtbx3D9-w)
