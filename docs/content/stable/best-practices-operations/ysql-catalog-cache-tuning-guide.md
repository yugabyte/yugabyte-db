---
title: Customizing the preloading of YSQL catalog caches
headerTitle: Customize preloading of YSQL catalog caches
linkTitle: YSQL catalog cache tuning
description: Trading off memory vs performance in YSQL catalog caches
headcontent: Trading off memory vs performance in YSQL catalog caches
tags:
  other: ysql
menu:
  stable:
    identifier: ysql-catalog-cache-tuning-guide
    parent: best-practices-operations
    weight: 50
type: docs
---

Many common PostgreSQL operations, such as parsing a query, planning, and so on, require looking up entries in PostgreSQL system catalog tables, including pg_class, pg_operator, pg_statistic, and pg_attribute, for PostgreSQL metadata for the columns, operators, and more.

For example, the following shows the logging output for a SELECT statement with catalog caching output enabled.

<details>
  <summary>Catalog caching log output</summary>

```sql
SET yb_debug_log_catcache_events=1;
SET client_min_messages=LOG;
SELECT distinct key, count(*) FROM part_par GROUP BY KEY;
```

```output.yaml
LOG:  catalog cache miss on cache with id 35:
target rel: pg_namespace (oid : 2615), index oid 2684
search keys: yugabyte
LINE 1: select distinct key, count(*) from part_par group by key;
                                           ^
LOG:  catalog cache miss on cache with id 35:
target rel: pg_namespace (oid : 2615), index oid 2684
search keys: public
LINE 1: select distinct key, count(*) from part_par group by key;
                                           ^
LOG:  catalog cache miss on cache with id 54:
target rel: pg_class (oid : 1259), index oid 2663
search keys: part_par, 11
LINE 1: select distinct key, count(*) from part_par group by key;
                                           ^
LOG:  catalog cache miss on cache with id 54:
target rel: pg_class (oid : 1259), index oid 2663
search keys: part_par, 2200
LINE 1: select distinct key, count(*) from part_par group by key;
                                           ^
LOG:  catalog cache miss on cache with id 2:
target rel: pg_am (oid : 2601), index oid 2652
search keys: 2
LINE 1: select distinct key, count(*) from part_par group by key;
                                           ^
LOG:  catalog cache miss on cache with id 45:
target rel: pg_proc (oid : 1255), index oid 2690
search keys: 2803
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 0:
target rel: pg_aggregate (oid : 2600), index oid 2650
search keys: pg_catalog.count
LOG:  catalog cache miss on cache with id 80:
target rel: pg_type (oid : 1247), index oid 2703
search keys: 23
LINE 1: select distinct key, count(*) from part_par group by key;
                                                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 23, 2277
LINE 1: select distinct key, count(*) from part_par group by key;
                                                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 23, 1560
LINE 1: select distinct key, count(*) from part_par group by key;
                                                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 23, 16
LINE 1: select distinct key, count(*) from part_par group by key;
                                                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 23, 1042
LINE 1: select distinct key, count(*) from part_par group by key;
                                                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 23, 17
LINE 1: select distinct key, count(*) from part_par group by key;
                                                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 23, 18
LINE 1: select distinct key, count(*) from part_par group by key;
                                                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 23, 1082
LINE 1: select distinct key, count(*) from part_par group by key;
                                                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 23, 3500
LINE 1: select distinct key, count(*) from part_par group by key;
                                                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 23, 700
LINE 1: select distinct key, count(*) from part_par group by key;
                                                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 23, 701
LINE 1: select distinct key, count(*) from part_par group by key;
                                                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 23, 869
LINE 1: select distinct key, count(*) from part_par group by key;
                                                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 23, 21
LINE 1: select distinct key, count(*) from part_par group by key;
                                                             ^
LOG:  catalog cache miss on cache with id 14:
target rel: pg_opclass (oid : 2616), index oid 2687
search keys: 9942
LINE 1: select distinct key, count(*) from part_par group by key;
                                                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 23, 1033
LINE 1: select distinct key, count(*) from part_par group by key;
                                                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 23, 29
LINE 1: select distinct key, count(*) from part_par group by key;
                                                             ^
LOG:  catalog cache miss on cache with id 14:
target rel: pg_opclass (oid : 2616), index oid 2687
search keys: 10020
LINE 1: select distinct key, count(*) from part_par group by key;
                                                             ^
LOG:  catalog cache miss on cache with id 4:
target rel: pg_amop (oid : 2602), index oid 2653
search keys: 9912, 23, 23, 3
LINE 1: select distinct key, count(*) from part_par group by key;
                                                             ^
LOG:  catalog cache miss on cache with id 4:
target rel: pg_amop (oid : 2602), index oid 2653
search keys: 9912, 23, 23, 1
LINE 1: select distinct key, count(*) from part_par group by key;
                                                             ^
LOG:  catalog cache miss on cache with id 4:
target rel: pg_amop (oid : 2602), index oid 2653
search keys: 9912, 23, 23, 5
LINE 1: select distinct key, count(*) from part_par group by key;
                                                             ^
LOG:  catalog cache miss on cache with id 4:
target rel: pg_amop (oid : 2602), index oid 2653
search keys: 1977, 23, 23, 1
LINE 1: select distinct key, count(*) from part_par group by key;
                                                             ^
LOG:  catalog cache miss on cache with id 5:
target rel: pg_amproc (oid : 2603), index oid 2655
search keys: 1977, 23, 23, 1
LINE 1: select distinct key, count(*) from part_par group by key;
                                                             ^
LOG:  catalog cache miss on cache with id 80:
target rel: pg_type (oid : 1247), index oid 2703
search keys: 20
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 20, 2277
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 20, 1560
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 20, 16
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 20, 1042
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 20, 17
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 20, 18
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 20, 1082
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 20, 3500
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 20, 700
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 20, 701
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 20, 869
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 20, 21
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 20, 23
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 14:
target rel: pg_opclass (oid : 2616), index oid 2687
search keys: 9943
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 20, 1033
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 12:
target rel: pg_cast (oid : 2605), index oid 2661
search keys: 20, 29
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 14:
target rel: pg_opclass (oid : 2616), index oid 2687
search keys: 10021
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 4:
target rel: pg_amop (oid : 2602), index oid 2653
search keys: 9912, 20, 20, 3
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 4:
target rel: pg_amop (oid : 2602), index oid 2653
search keys: 9912, 20, 20, 1
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 4:
target rel: pg_amop (oid : 2602), index oid 2653
search keys: 9912, 20, 20, 5
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 4:
target rel: pg_amop (oid : 2602), index oid 2653
search keys: 1977, 20, 20, 1
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 5:
target rel: pg_amproc (oid : 2603), index oid 2655
search keys: 1977, 20, 20, 1
LINE 1: select distinct key, count(*) from part_par group by key;
                             ^
LOG:  catalog cache miss on cache with id 55:
target rel: pg_class (oid : 1259), index oid 2662
search keys: 16907
LOG:  catalog cache miss on cache with id 32:
target rel: pg_index (oid : 2610), index oid 2679
search keys: 3379
LOG:  catalog cache miss on cache with id 2:
target rel: pg_am (oid : 2601), index oid 2652
search keys: 9900
LOG:  catalog cache miss on cache with id 7:
target rel: pg_attribute (oid : 1249), index oid 2659
search keys: 3379, 1
LOG:  catalog cache miss on cache with id 43:
target rel: pg_partitioned_table (oid : 3350), index oid 3351
search keys: 16907
LOG:  catalog cache miss on cache with id 5:
target rel: pg_amproc (oid : 2603), index oid 2655
search keys: 9912, 23, 23, 1
LOG:  catalog cache miss on cache with id 32:
target rel: pg_index (oid : 2610), index oid 2679
search keys: 2187
LOG:  catalog cache miss on cache with id 7:
target rel: pg_attribute (oid : 1249), index oid 2659
search keys: 2187, 1
LOG:  catalog cache miss on cache with id 55:
target rel: pg_class (oid : 1259), index oid 2662
search keys: 16912
LOG:  catalog cache miss on cache with id 55:
target rel: pg_class (oid : 1259), index oid 2662
search keys: 16917
LOG:  catalog cache miss on cache with id 55:
target rel: pg_class (oid : 1259), index oid 2662
search keys: 16922
LOG:  catalog cache miss on cache with id 4:
target rel: pg_amop (oid : 2602), index oid 2653
search keys: 1976, 23, 23, 3
LOG:  catalog cache miss on cache with id 4:
target rel: pg_amop (oid : 2602), index oid 2653
search keys: 1976, 20, 20, 3
LOG:  catalog cache miss on cache with id 32:
target rel: pg_index (oid : 2610), index oid 2679
search keys: 2678
LOG:  catalog cache miss on cache with id 7:
target rel: pg_attribute (oid : 1249), index oid 2659
search keys: 2678, 1
LOG:  catalog cache miss on cache with id 32:
target rel: pg_index (oid : 2610), index oid 2679
search keys: 16915
LOG:  catalog cache miss on cache with id 7:
target rel: pg_attribute (oid : 1249), index oid 2659
search keys: 16915, 1
LOG:  catalog cache miss on cache with id 7:
target rel: pg_attribute (oid : 1249), index oid 2659
search keys: 16915, 2
LOG:  catalog cache miss on cache with id 32:
target rel: pg_index (oid : 2610), index oid 2679
search keys: 16916
LOG:  catalog cache miss on cache with id 7:
target rel: pg_attribute (oid : 1249), index oid 2659
search keys: 16916, 1
LOG:  catalog cache miss on cache with id 32:
target rel: pg_index (oid : 2610), index oid 2679
search keys: 16928
LOG:  catalog cache miss on cache with id 7:
target rel: pg_attribute (oid : 1249), index oid 2659
search keys: 16928, 1
LOG:  catalog cache miss on cache with id 7:
target rel: pg_attribute (oid : 1249), index oid 2659
search keys: 16928, 2
LOG:  catalog cache miss on cache with id 32:
target rel: pg_index (oid : 2610), index oid 2679
search keys: 16920
LOG:  catalog cache miss on cache with id 7:
target rel: pg_attribute (oid : 1249), index oid 2659
search keys: 16920, 1
LOG:  catalog cache miss on cache with id 7:
target rel: pg_attribute (oid : 1249), index oid 2659
search keys: 16920, 2
LOG:  catalog cache miss on cache with id 32:
target rel: pg_index (oid : 2610), index oid 2679
search keys: 16921
LOG:  catalog cache miss on cache with id 7:
target rel: pg_attribute (oid : 1249), index oid 2659
search keys: 16921, 1
LOG:  catalog cache miss on cache with id 32:
target rel: pg_index (oid : 2610), index oid 2679
search keys: 16929
LOG:  catalog cache miss on cache with id 7:
target rel: pg_attribute (oid : 1249), index oid 2659
search keys: 16929, 1
LOG:  catalog cache miss on cache with id 7:
target rel: pg_attribute (oid : 1249), index oid 2659
search keys: 16929, 2
LOG:  catalog cache miss on cache with id 32:
target rel: pg_index (oid : 2610), index oid 2679
search keys: 16925
LOG:  catalog cache miss on cache with id 7:
target rel: pg_attribute (oid : 1249), index oid 2659
search keys: 16925, 1
LOG:  catalog cache miss on cache with id 7:
target rel: pg_attribute (oid : 1249), index oid 2659
search keys: 16925, 2
LOG:  catalog cache miss on cache with id 32:
target rel: pg_index (oid : 2610), index oid 2679
search keys: 16926
LOG:  catalog cache miss on cache with id 7:
target rel: pg_attribute (oid : 1249), index oid 2659
search keys: 16926, 1
LOG:  catalog cache miss on cache with id 32:
target rel: pg_index (oid : 2610), index oid 2679
search keys: 16930
LOG:  catalog cache miss on cache with id 7:
target rel: pg_attribute (oid : 1249), index oid 2659
search keys: 16930, 1
LOG:  catalog cache miss on cache with id 7:
target rel: pg_attribute (oid : 1249), index oid 2659
search keys: 16930, 2
LOG:  catalog cache miss on cache with id 67:
target rel: pg_tablespace (oid : 1213), index oid 2697
search keys: 1663
LOG:  catalog cache miss on cache with id 45:
target rel: pg_proc (oid : 1255), index oid 2690
search keys: 1219
LOG:  catalog cache miss on cache with id 63:
target rel: pg_statistic (oid : 2619), index oid 2696
search keys: 16907, 2, t
LOG:  catalog cache miss on cache with id 38:
target rel: pg_operator (oid : 2617), index oid 2688
search keys: 96
LOG:  catalog cache miss on cache with id 38:
target rel: pg_operator (oid : 2617), index oid 2688
search keys: 410
 key | count
-----+-------
   1 |     1
  11 |     1
```

</details>

&nbsp;

Each PostgreSQL backend (process) caches such metadata for performance reasons. In YugabyteDB, misses on these caches need to be loaded from the YB-Master leader. As a result, initial queries on that backend can be slow until these caches are warm, especially if the YB-Master leader is in a different region.

## Key settings

There is a tradeoff between:

- Latency of loading these catalog entries from a remote YB-Master; and
- Memory cost of prepopulating entries ahead of time.

You can customize this tradeoff to control preloading of entries into PostgreSQL caches.

### Default behavior

By default, YSQL backends do not preload any catalog entries.

On most schema changes, running backends invalidate their caches incrementally and refresh such invalidated entries directly from the leader yb-master. This can result in a slight effect on the latency and memory usage of running queries but it should not be significant in most cases.

In rare cases, a full catalog refresh may be needed (this typically happens through an intermediate response cache on the local YB-TServer to minimize load on the yb-master). Such a rare full refresh may cause a more pronounced latency effect on running queries as well as a noticeable spike in memory consumption. If you encounter such cases commonly, report these at {{<issue 23785>}}.

## Problem scenarios and recommendations

The following are some scenarios where you may want to tweak the catalog cache preloading behavior.

### Initial queries on a new connection are slow

Initial queries on new connections may be slightly slower until the PostgreSQL catalog cache is warmed up. This effect may be particularly significant in two cases:

1. Multi-region clusters (where the master leader is far away from the PostgreSQL backend).
1. High connection churn. That is, when the client does not use a steady pool of connections.

To confirm that catalog caching is the cause of this initial latency, see [Confirm that catalog cache misses are a root cause of latency / load](#confirm-catalog-cache-misses-root-cause-of-latency).

**Possible solutions**

- [Use connection pooling](#connection-pooling) to reuse existing connections.
- [Preload additional system tables](#preload-additional-system-tables).

### High CPU load on YB-Master leader

If the client does not have a steady pool of connections, the resulting connection churn may cause high load on the YB-Master leader as these caches are warmed up repeatedly on each new PostgreSQL connection.

To confirm that catalog caching is the cause of this, see [Confirm that catalog cache misses are a root cause of latency / load](#confirm-catalog-cache-misses-root-cause-of-latency).

**Possible solutions**

- [Use connection pooling](#connection-pooling) to reuse existing connections.
- [Preload additional system tables](#preload-additional-system-tables).
- In v2026.1.3.0 and later, the YB-Master leader limits how many catalog prefetches it serves at once. See [Prefetch admission on the YB-Master leader](#prefetch-admission).

### High memory usage on PostgreSQL backends

On the flip side, automatic preloading of caches may result in higher memory usage of PostgreSQL backends than desired.

In v2026.1.3.0 and later, that cost is lower in two places: peak memory while a connection is starting, and the memory the PostgreSQL backend holds after startup. See [Memory during catalog preload](#catalog-preload-memory).

**Possible solutions**

- [Minimal catalog cache preloading](#minimal-catalog-cache-preloading).

## Solution details

### Use connection pooling {#connection-pooling}

When there is significant connection churn, the warm up of catalog caches on each new connection can cause high initial client latency and CPU load on the YB-Master leader process. Connection pooling allows better reuse of connections across different queries, so more queries should land on a backend with a warm cache.

To set up connection pooling, explore the following approaches:

- [Server-side connection pooling](../../additional-features/connection-manager-ysql/) using YSQL Connection Manager (Early Access in `v2024.2`).
- [Client-side connection pooling](/stable/develop/drivers-orms/smart-drivers/#connection-pooling) using smart drivers.
- [Intermediate connection pooling](https://www.yugabyte.com/blog/database-connection-management/) through tools like PgBouncer and Odyssey.

### Preload additional system tables {#preload-additional-system-tables}

When enabled, all catalog cache entries corresponding to specific PostgreSQL catalog tables are preloaded (both on regular PostgreSQL backend startup and after a schema change). This decreases warm up time for these caches, thereby decreasing the latency impact of initial queries on new connections. The downside is that it causes more memory consumption on all backends. In v2026.1.3.0 and later, [preload uses less memory](#catalog-preload-memory) while a connection is starting and after it is idle.

To preload system tables, set the [YB-TServer flag](../../reference/configuration/yb-tserver/#catalog-flags)  `--ysql_catalog_preload_additional_tables=true` to preload caches for the following tables:

- pg_am
- pg_amproc
- pg_cast
- pg_inherits
- pg_policy
- pg_proc
- pg_tablespace
- pg_trigger

To customize preloading in a more granular way, refer to [Identify the specific tables to preload](#identify-the-specific-tables-to-be-preloaded).

Set the [YB-TServer flag](../../reference/configuration/yb-tserver/#catalog-flags) `--ysql_catalog_preload_additional_table_list=\<list of pg tables\>` to populate caches for specified tables in addition to the default list.

For example:

```yaml
--ysql_catalog_preload_additional_table_list=pg_operator,pg_amop,pg_cast,pg_aggregate
```

### Memory during catalog preload {#catalog-preload-memory}

In v2026.1.3.0 and later, enabling catalog preload uses less memory in two places:

- Peak memory while a connection is starting.
- Idle memory of the PostgreSQL backend after startup.

### Minimal catalog cache preloading {#minimal-catalog-cache-preloading}

When enabled, only a small subset of the catalog cache entries is preloaded. This reduces the memory spike that results, but can increase the initial query latency when [additional tables are preloaded](#preload-additional-system-tables).

To enable minimal catalog cache preloading, set the [YB-TServer flag](../../reference/configuration/yb-tserver/#catalog-flags) `--ysql_minimal_catalog_caches_preload=true`.

### Prefetch admission on the YB-Master leader {#prefetch-admission}

When a PostgreSQL backend starts, or refreshes its catalog cache, it prefetches whole catalog tables from the YB-Master leader. A DDL invalidates those cached results on every node, so a fleet-wide event can send a prefetch from every YB-TServer to the leader at the same time. Serving a prefetch is CPU bound, so past the leader's capacity every prefetch slows in proportion to how many are in flight, and connections begin to time out.

In v2026.1.3.0 and later, the leader admits only a bounded number of prefetches at a time and rejects the rest. The client retries a rejected prefetch against the same leader on an exponential backoff. Each admitted prefetch then runs at the speed the leader can actually serve. Ordinary catalog reads are never bounded, because they happen inside a query that is already running.

This is on by default. On an upgraded universe it takes effect only after the upgrade is finalized. See [enable_ysql_catalog_prefetch_admission](../../reference/configuration/yb-master/#enable-ysql-catalog-prefetch-admission).

To see whether the bound is being reached, watch the following YB-Master metrics on the leader:

| Metric | Description |
| :--- | :--- |
| ysql_catalog_prefetches_in_progress | Prefetches the leader is currently serving. |
| ysql_catalog_prefetch_rejections | Prefetches rejected because the limit was reached. A rising count means the bound is binding, and clients are retrying. |

Two flags tune the bound. Change them only if the metrics show a problem.

| Flag | Default | Effect |
| :--- | :--- | :--- |
| [master_max_concurrent_ysql_catalog_prefetches](../../reference/configuration/yb-master/#master-max-concurrent-ysql-catalog-prefetches) | `-1`, resolved at startup to `max(8, 2 * cores)` | How many prefetches the leader serves at once. `0` means no limit. |
| [master_new_ysql_catalog_prefetch_percent](../../reference/configuration/yb-master/#master-new-ysql-catalog-prefetch-percent) | `50` | The share of that limit available to a prefetch that is just starting. A prefetch already under way, and one refreshing a catalog cache, use the full limit. |

Set the limit generously if you set it by hand. A limit above what the leader can serve never binds, but a limit below it rejects prefetches the leader could have served. A client rejected repeatedly runs out its RPC deadline, 10 minutes by default, and the connection fails rather than merely starting slowly.

In v2026.1.3.0 and later, a version-bumping DDL also waits before it runs when the leader's prefetch load is high. The session waits only for the prefetch wave that its own DDL causes, and the wait does not fail the statement. How long it waits is the YSQL configuration parameter `yb_ddl_wait_for_master_prefetch_drain_ms`.

| Parameter | Default | Effect |
| :--- | :--- | :--- |
| `yb_ddl_wait_for_master_prefetch_drain_ms` | `30000` (30 seconds) | How long the session waits for the leader to drain catalog prefetches before a version-bumping DDL. The maximum is one day. Set it to `0` to skip the wait and restore the previous behavior. |

## Confirm catalog cache misses are a root cause of latency / load {#confirm-catalog-cache-misses-root-cause-of-latency}

To confirm that catalog cache misses are a cause of latency or load, use the following techniques:

1. Run [EXPLAIN (ANALYZE, DIST) \<query\>](../../launch-and-manage/monitor-and-alert/query-tuning/explain-analyze/#:~:text=Index%20Writes.-,Catalog%20Read%20Requests,-%3A%20Number%20of%20requests) on the first query on a new connection that shows a high number of Catalog Reads. A subsequent run of the same EXPLAIN (ANALYZE, DIST) typically shows a drop in the number of Catalog Reads.

2. Check metrics for a [high number](https://docs.yugabyte.com/images/yp/metrics114.png) of [Catalog Cache Misses](../../yugabyte-platform/alerts-monitoring/anywhere-metrics/#ysql-ops-and-latency:~:text=on%20other%20metrics.-,Catalog%20Cache%20Misses,-During%20YSQL%20query).

    There should be a [corresponding rate of increase of YB-Master Read RPCs](../../launch-and-manage/monitor-and-alert/metrics/ybmaster/#:~:text=handler_latency_yb_tserver_TabletServerService_Read).

3. [YBA Performance Advisor](../../yugabyte-platform/alerts-monitoring/performance-advisor/) shows the anomaly **Excessive Catalog Reads**.

4. [Manually collect logs](#manually-collecting-logs-for-catalog-reads).

## Identify specific tables to be preloaded {#identify-the-specific-tables-to-be-preloaded}

From the [Catalog Cache Misses](../../yugabyte-platform/alerts-monitoring/anywhere-metrics/#ysql-ops-and-latency:~:text=on%20other%20metrics.-,Catalog%20Cache%20Misses,-During%20YSQL%20query) metrics dashboard, identify the PostgreSQL catalog table names that are causing the highest misses.

You can do this manually or by using the Outlier Tables view on the dashboard. To see which catalog tables cause `CatalogRead` waits, query [Active Session History](../../explore/observability/active-session-history/#find-the-catalog-tables-behind-catalog-reads) for the relation OID in `wait_event_aux`. After you identify the top N catalog tables, add them one by one to the `--ysql_catalog_preload_additional_table_list` flag until the first connection latency is acceptable. It might be sufficient to just set `--ysql_catalog_preload_additional_tables=true` in most cases.

If there are still a significant number of misses to these tables after preloading them, [manually collect logs](#manually-collecting-logs-for-catalog-reads) and share them with Yugabyte Support.

## Manually collect logs for catalog reads {#manually-collecting-logs-for-catalog-reads}

If the catalog reads can be traced to a specific query, set the following configuration parameters and run [EXPLAIN (ANALYZE, DIST) \<query\>](../../launch-and-manage/monitor-and-alert/query-tuning/explain-analyze/#:~:text=Distributed%20Storage%20Counters):

```sql
SET yb_debug_log_catcache_events = 1;
SET backtrace_functions = 'SearchCatCacheMiss';
SET client_min_messages = LOG;
```

Collect the output from this session.

If you are unable to identify a specific query, set the flag [`--ysql_pg_conf_csv`](../../reference/configuration/all-flags-yb-tserver/#ysql-pg-conf-csv) to include  `yb_debug_log_catcache_events=1` for a short duration and collect the PostgreSQL log file (doing so may affect performance significantly).
