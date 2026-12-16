---
title: Databases in YugabyteDB Anywhere
headerTitle: Databases
linkTitle: Databases
description: Find large or busy databases, tables, and tablets.
headcontent: Find large or busy databases, tables, and tablets
menu:
  stable_yugabyte-platform:
    parent: alerts-monitoring
    identifier: databases-anywhere
    weight: 55
type: docs
---

Use **Databases** to see which YSQL database or YCQL keyspace is large or busy, and which tables, tablets, and queries drive it.

Select a row to go down a level, from a database to its tables and from a table to its tablets. Use the breadcrumb to go back. Expand a row to see the top queries that touched it.

## Before you begin

**Databases** is available on a universe where [Performance Monitoring](../../troubleshoot/universe-issues/#perf-advisor-collector) is enabled.

Performance Monitoring has two collection modes:

- **Basic** lists each database, table, and tablet: name, type, schema, partition, leader node, and follower nodes.
- **Advanced observability** adds size, load, CPU, and the top queries for each row. It also adds [Cluster Load](../cluster-load/) and [Metrics](../anywhere-metrics/#advanced-metrics) on the **Performance** tab. Advanced Observability is a licensed feature. If you do not already have a license, contact {{% support-platform %}}.

On the universe, click **Actions > More > Enable Performance Monitoring**. Under **Collection mode**, choose **Basic** or **Advanced observability**, and click **Apply Changes**.

If Performance Monitoring is already enabled in Basic mode, click **Actions > More > Enable Advanced Observability** to switch to Advanced.

To disable Advanced Observability, click **Actions > More > Disable Advanced Observability**. Disabling Advanced Observability removes **Cluster Load** and **Metrics**. The database, table, and tablet lists stay, without size, load, CPU, or top queries.

To disable Performance Monitoring, click **Actions > More > Disable Performance Monitoring**.

## Databases

Open the universe, select **Performance**, and then select **Databases**.

You can filter the view by API (to view YSQL databases or YCQL keyspaces) and time range. Values are calculated over the selected time range (the window).

A table dropped or a tablet deleted after the start time stays in the list, including after a tablet split. Set the start time after that change to see only objects that still exist.

You can also filter the current list by database, table, or relation name, or by tablet ID. Press **Enter** to apply. System databases and keyspaces are not included.

Lists sort by name by default. Choose a numeric column to sort largest first.

Above the list, **Total Databases** (YSQL) or **Total Keyspaces** (YCQL) counts the databases. With Advanced Observability, **Total Size** is their size on disk.

| Column | Description |
| :--- | :--- |
| Database Name / Keyspace Name | Name of the database or keyspace. |
| Size | Latest size on disk in the window (SST files and WAL), summed across nodes. Requires Advanced observability. |
| # of Connections | Average active sessions in this database over the window, from [Active Session History](../../../launch-and-manage/monitor-and-alert/active-session-history-monitor/), across all wait events. Requires Advanced observability. |
| Calls/Sec | Calls per second for all statements run in this database, over the window. Requires Advanced observability. |
| CPU % | Share of the universe's vCPUs used by this database. This is the average number of CPU-active sessions in the database, divided by the total vCPUs across the universe's nodes. YSQL only. Requires Advanced observability. |

YCQL keyspaces have no CPU share. CPU % comes from YSQL activity.

## Relations

In the **Databases** list, select a database or keyspace row to list its relations.

Above the list, **Total Relations** counts tables, indexes, and materialized views. With Advanced observability, **Total Size** is their size on disk.

| Column | Description |
| :--- | :--- |
| Name | Table, index, or materialized view name. A dropped relation's name is shown in gray; hover over the name to see that it was dropped. |
| Type | **Table**, **Index**, or **Materialized View**. |
| Schema | Schema name. YSQL only. |
| Size | Size on disk. Requires Advanced observability. |

For YSQL, select a relation's name to open its details: columns, indexes, or the materialized view definition. Selecting an index opens its table's details with that index expanded.

## Tablets

In the **Relations** list, select a table row to list its tablets.

Above the list, **Total Tablets** counts the tablets. With Advanced observability, **Total Size** is their size on disk.

| Column | Description |
| :--- | :--- |
| Tablet ID | Tablet ID. A tablet deleted during the window is marked. Hover over the marker to see when it was deleted. |
| Size | Size on disk. Requires Advanced observability. |
| Partition | Key range the tablet covers. |
| Leader Node | Node hosting the tablet leader. |
| Follower Nodes | Nodes hosting followers. Further nodes collapse into a **+N** tag. |

## Top queries

Requires Advanced Observability.

To display queries, expand (click **+**) a database, table, or tablet row (depending on the view you are in) to open its top queries: the statements that touched that object during the window. The panel title is the object name followed by **Top Queries**.

The columns match **Queries** on [Cluster Load](../cluster-load/#queries): load (**Total Load**, **Avg Active Context**), wait events grouped by type or by event, latency (average, P90, and P99), **Calls/Sec**, and rows per call. Select a query to open its details.

## Find the database using the most CPU

On a universe with Advanced Observability:

1. Open **Performance > Databases** and choose **Last 6 hours**.

1. Sort by **CPU %**. The top row is the database using the largest share of the universe's vCPUs.

1. Expand that row. Its top queries are ordered by load.

1. Select the database, then sort the tables by **Size**.

1. Select a large table. Under **Leader Node**, many leaders on one node means the tablet leaders are unevenly spread.

1. Expand a tablet row and select a query to open its details.
