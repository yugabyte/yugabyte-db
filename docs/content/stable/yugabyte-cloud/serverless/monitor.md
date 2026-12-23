---
title: Monitor a Serverless Postgres cluster in YugabyteDB Aeon
headerTitle: Monitor a cluster
linkTitle: Monitor a cluster
description: View the cluster summary and time series charts of performance metrics for a Serverless Postgres cluster.
headcontent: Evaluate cluster performance with time series charts
menu:
  stable_yugabyte-cloud:
    identifier: aeon-serverless-monitor
    parent: aeon-serverless
    weight: 30
type: docs
---

Use metrics to monitor the performance of your cluster, and to decide whether an endpoint needs to be resized. For information on resizing an endpoint, see [Edit compute](../manage/#edit-compute).

To monitor a cluster, click **Clusters** in the left navigation and open the cluster. Metrics are available on the following tabs:

- [Overview](#overview) shows a summary of the cluster and four key metrics.
- [Monitoring](#monitoring) shows the full set of metrics, grouped by category.

On both tabs, you can do the following:

- Choose what the charts show; you can show metrics for the whole cluster, or for a single endpoint.
- Choose the time range.
- Click **Refresh** to update the charts.

## Overview

The **Overview** tab displays a summary of the cluster, along with time series charts of key performance metrics.

The summary includes the following:

- **Provider** and **Region** where the cluster is deployed.
- **Total AMP vCPU** and **Total Memory** of all the cluster's endpoints.
- **Endpoints**, the number of compute endpoints in the cluster.
- **Cluster ID**, which you can copy.

The **Key Metrics** section displays the following charts.

| Graph | Description | Use |
| :--- | :--- | :--- |
| SQL Operations/Sec | The number of SQL statements run per second. | If the count drops significantly below average, it might indicate an application connection failure. If the count is much higher than average, it could indicate a DDoS, security incident, and so on. Coordinate with your application team because there could be legitimate reasons for dips and spikes. |
| SQL Average Latency (ms) | The average time (in milliseconds) to run a SQL statement. | When latency is close to or higher than your application SLA, it may be a cause for concern. Spikes can also come from occasional expensive queries, such as `count(*)` on a large table. |
| CPU Usage (Percent) | The percentage of the endpoint's AMP vCPU in use. | If usage stays high, consider a larger compute size for the endpoint. |
| Disk Usage (GiB) | The amount of storage used by the cluster's data. | Shows how your data grows over time. |

## Monitoring

The **Monitoring** tab groups metrics on the following tabs:

- [SQL](#sql)
- [Resources](#resources)
- [Storage & I/O](#storage-i-o)

### SQL

| Graph | Description | Use |
| :--- | :--- | :--- |
| SQL Operations/Sec | The number of SQL statements run per second. | If the count drops significantly below average, it might indicate an application connection failure. If the count is much higher than average, it could indicate a DDoS, security incident, and so on. Coordinate with your application team because there could be legitimate reasons for dips and spikes. |
| SQL Average Latency (ms) | The average time (in milliseconds) to run a SQL statement. | When latency is close to or higher than your application SLA, it may be a cause for concern. |
| Connections | The number of client connections to the endpoint. | When connections reach `max_connections`, new connections are refused. |
| Transactions/Sec | The number of transactions committed and rolled back per second. | A rise in rollbacks can indicate application errors or conflicts between transactions. |
| Rows/Sec | The number of rows returned, fetched, inserted, updated, and deleted per second. | Many more rows returned than fetched usually means queries are scanning tables sequentially; consider adding indexes. |
| Connections by State | The number of connections that are active, idle, and idle in a transaction. | Connections left idle in a transaction hold locks and stop vacuum from removing dead rows. Consider setting `idle_in_transaction_session_timeout`. |
| Longest Open Transaction | The age of the oldest open transaction. | Long-running transactions stop vacuum from removing dead rows, which causes table bloat, and can hold locks that block other sessions. |
| Locks by Mode | The number of locks held, by lock mode. | A rise in exclusive locks together with rising latency indicates lock contention. |
| Deadlocks/Sec | The number of deadlocks detected per second. | PostgreSQL resolves a deadlock by canceling one of the transactions. If deadlocks recur, check that the application acquires locks in a consistent order. |
| Temporary File Writes | The amount of data written to temporary files per second. | Queries write temporary files when a sort or hash doesn't fit in `work_mem`. If writes are frequent, consider increasing `work_mem` in the [Postgres settings](../manage/#edit-endpoint-settings). |
| Temporary Files Created/Sec | The number of temporary files created per second. | See Temporary File Writes. |

### Resources

| Graph | Description | Use |
| :--- | :--- | :--- |
| CPU Usage (Percent) | The percentage of the endpoint's AMP vCPU in use. | If usage stays high, consider a larger compute size for the endpoint. |
| Memory Usage (Percent) | The percentage of the endpoint's memory in use. | If usage stays high, consider a larger compute size for the endpoint. |
| vCPU Usage | The amount of AMP vCPU in use. | Compare with the endpoint's compute size. |
| CPU Throttling (Percent) | The percentage of CPU scheduling periods in which the endpoint reached its AMP vCPU limit and was held back. | Sustained throttling means the workload needs more AMP vCPU. |
| Memory Breakdown (GiB) | Memory used by the endpoint's processes (RSS) and by its page cache, against its memory limit. | Shows whether memory use is from processes or cache. |
| Resource Pressure (Percent) | The percentage of time that work on the endpoint was stalled waiting for CPU, memory, or I/O. | Sustained pressure means the endpoint is undersized for the workload. |
| Network Traffic | The amount of data received and transmitted per second. | Shows the amount of network traffic to and from the endpoint. |
| Network Errors and Drops/Sec | The number of network packets received or transmitted with errors, or dropped, per second. | Persistent errors can indicate an infrastructure issue. Contact {{% support-cloud %}}. |
| Endpoint Availability | The number of endpoints that are ready, and the number whose PostgreSQL is reachable. | An endpoint scaled to zero counts as neither, so a drop isn't necessarily an outage. |
| Postgres Downtime (ms) | The time PostgreSQL was unavailable in each 5-minute window, and the length of any outage in progress. | Downtime is expected while an endpoint restarts or is replaced, such as after resizing it or changing a setting that requires a restart. Unexpected downtime can indicate a crash. |
| Restarts and OOM Kills | The number of endpoint container restarts and out-of-memory (OOM) kills in each 5-minute window. | OOM kills mean the workload needs more memory than the endpoint has. Consider a larger compute size, or reduce memory use (for example, by lowering `work_mem` or the number of connections). |

### Storage & I/O

An endpoint keeps no data files of its own. It reads pages from its caches, and fetches pages that aren't cached from the pageserver. For more information, see [Edit endpoint settings](../manage/#edit-endpoint-settings).

| Graph | Description | Use |
| :--- | :--- | :--- |
| Disk Usage (GiB) | The amount of storage used by the cluster's data. | Shows how your data grows over time. |
| Buffer Cache Hit Ratio (Percent) | The percentage of page reads served from PostgreSQL shared buffers. | A ratio close to 100 means most reads are served from memory. A low or falling ratio can mean the working set no longer fits in memory; consider a larger compute size. |
| File Cache Hit Ratio (Percent) | The percentage of page reads that miss shared buffers and are served from the endpoint's local file cache. | Reads that miss both caches go to the pageserver, which is slower. A low ratio can mean the working set no longer fits in the cache; consider a larger compute size. |
| Storage Reads/Sec | The number of block reads per second that missed shared buffers, and the number that also missed the local file cache and went to storage. | Rising storage reads, together with falling cache hit ratios, usually mean higher query latency. |
| Storage Read Latency P95 (ms) | The 95th percentile time (in milliseconds) to fetch a page from the pageserver. | Every cache miss waits this long, so high storage read latency raises query latency. |
| Local File Cache (GiB) | The local file cache in use and its limit, and the working set (the data read in the last hour). | A working set larger than the cache limit means reads go to storage; consider a larger compute size. |
| Local Disk Throughput | The amount of data read from and written to the endpoint's local disk per second. The local disk holds the data directory and the local file cache. | |
| Block I/O Time (ms/Sec) | The time (in milliseconds) per second that PostgreSQL spent reading and writing data blocks. | If I/O time is a large share of query time, the workload is I/O bound; check the cache hit ratios. |
