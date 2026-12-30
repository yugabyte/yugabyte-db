---
title: Monitor with Active Session History
headerTitle: Monitor with Active Session History
linkTitle: Active Session History
description: Use Active Session History to monitor and troubleshoot performance issues in YugabyteDB.
headContent: Use Active Session History to monitor and troubleshoot performance issues in YugabyteDB
menu:
  stable:
    parent: monitor-and-alert
    identifier: ash-monitor
    weight: 120
type: docs
rightNav:
  hideH4: true
---

[Active Session History](../../../explore/observability/active-session-history/) (ASH) provides a powerful way to troubleshoot performance by giving you a real-time and historical view of your database's activity. ASH captures samples of active sessions and exposes them through a set of SQL views. By querying these views, you can analyze wait events, identify performance bottlenecks, and understand where your database is spending its time.

ASH is currently available for YSQL, YCQL, and YB-TServer, and records wait events like CPU, WaitOnCondition, RPCWait, and Disk IO.

By analyzing this data, you can troubleshoot performance by answering questions like:

- Why is a specific query or application slow?

- Which queries are causing the most database load?

## Configure ASH

To run ASH queries, regardless of whether you are using YSQL or YCQL, the YSQL API must be enabled on your universe (the default).

If YSQL is not enabled on your universe, you can enable it by setting the [enable_ysql](../../../reference/configuration/yb-tserver/#enable-ysql) flag to true on your Master and TServer servers. If you are using YugabyteDB Anywhere, to enable YSQL refer to [Enable database endpoints and authorization](../../../yugabyte-platform/security/authorization-platform/#enable-database-endpoints-and-authorization).

To configure ASH, you can set the following YB-TServer flags for each node of your cluster.

| Flag | Description |
| :--- | :---------- |
| ysql_yb_enable_ash | Enables ASH. Changing this flag requires a TServer restart. Default: true |
| ysql_yb_ash_circular_buffer_size | Size (in KiB) of circular buffer where the samples are stored. <br> Defaults:<ul><li>32768 (32 MiB) for 1-2 cores</li><li>65536 (64 MiB) for 3-4 cores</li><li>131072 (128 MiB) for 5-8 cores</li><li>262144 (256 MiB) for 9-16 cores</li><li>524288 (512 MiB) for 17-32 cores</li><li>1048576 (1024 MiB) for more than 32 cores</li></ul> Changing this flag requires a TServer restart. |
| ysql_yb_ash_sampling_interval_ms | Sampling interval (in milliseconds). Changing this flag doesn't require a TServer restart. Default: 1000 |
| ysql_yb_ash_sample_size | Maximum number of events captured per sampling interval. Changing this flag doesn't require a TServer restart. Default:  500 |

## YSQL views

ASH exposes the following views in each node to analyze and troubleshoot performance issues.

### yb_active_session_history

This view provides a list of wait events and their metadata. The columns of the view are described in the following table.

| Column | Type | Description |
| :----- | :--- | :---------- |
| sample_time | timestamp | Timestamp when the sample was captured |
| root_request_id | UUID | A 16-byte UUID that is generated per request. Generated for queries at YSQL/YCQL layer. |
| rpc_request_id | integer | ID for internal requests, it is a monotonically increasing number for the lifetime of a YB-TServer. |
| wait_event_component | text | Component of the wait event, which can be YSQL, YCQL, or TServer. |
| wait_event_class | text | Class of the wait event, such as TabletWait, RocksDB, and so on.  |
| wait_event | text | Name of the wait event. |
| wait_event_type | text | Type of the wait event such as CPU, WaitOnCondition, RPCWait, Disk IO, and so on. |
| wait_event_aux | text | Additional information for the wait event, when available. For TServer events tied to a tablet, the first 15 characters of the tablet ID; for YCQL read/write events with table context, the first 15 characters of the table ID; for YSQL `WaitingOnTServer` events, the RPC name; for YSQL read and write events, the OID of the relation the request is sent to. Null for most other events. |
| wait_event_code | bigint | Code of the wait event. |
| top_level_node_id | UUID | 16-byte TServer UUID of the YSQL/YCQL node where the query is being executed. |
| query_id | bigint | Query ID as seen on the `/statements` endpoint. This can be used to join with [pg_stat_statements](../../../launch-and-manage/monitor-and-alert/query-tuning/pg-stat-statements/)/[ycql_stat_statements](../../../launch-and-manage/monitor-and-alert/query-tuning/ycql-stat-statements/). See [Constant query identifiers](#constant-query-identifiers). |
| pid | bigint | PID of the process that is executing the query. For YCQL and background activities, this will be the YB-TServer PID. |
| client_node_ip | text | IP address of the client which sent the query to YSQL/YCQL. Null for background activities. |
| sample_weight | float | If in any sampling interval there are too many events, YugabyteDB only collects `ysql_yb_ash_sample_size` samples/events. Based on how many were sampled, weights are assigned to the collected events. <br><br>For example, if there are 200 events, but only 100 events are collected, each of the collected samples will have a weight of (200 / 100) = 2.0 |
| ysql_dbid | oid | Database OID of the YSQL database. This is 0 for YCQL databases.  |
| ysql_userid | oid | User OID of the YSQL user. This is 0 for YCQL users. |
| pss_mem_bytes | bigint | Proportional Set Size (PSS) memory of the YSQL process in Linux builds. Resident Set Size (RSS) memory of the YSQL process in macOS builds. Both values are in bytes. |


### yb_wait_event_desc

This view displays the class, type, name, and description of each wait event. The columns of the view are described in the following table.

| Column | Type | Description |
| :----- | :--- | :---------- |
| wait_event_class | text | Class of the wait event, such as TabletWait, RocksDB, and so on. |
| wait_event_type | text | Type of the wait event such as CPU, WaitOnCondition, RPCWait, Disk IO, and so on. |
| wait_event | text | Name of the wait event. |
| wait_event_code | bigint | Code of the wait event. |
| wait_event_description | text | Description of the wait event. |
| wait_event_aux_description | text | Information about what type of auxiliary data the wait event contains. For example, if the wait event contains a tablet ID (first 15 characters), table ID (first 15 characters), RPC name, or relation OID. |


## Constant query identifiers

These fixed constants are used to identify various YugabyteDB background activities. The query IDs of the fixed constants are described in the following table.

| Query ID | Wait Event Component | Description |
| :------- | :------------------- | :---------- |
| 1 | TServer | Query ID for write ahead log (WAL) appender thread. |
| 2 | TServer | Query ID for background flush tasks. |
| 3 | TServer | Query ID for background compaction tasks. |
| 4 | TServer | Query ID for Raft update consensus. |
| 5 | YSQL/TServer | Default query ID, assigned in the interim before pg_stat_statements calculates a proper ID for the query. |
| 6 | TServer | Query ID for write ahead log (WAL) background sync. |
| 7 | YSQL | Query ID for YSQL background workers. |
| 8 | TServer | Query ID for remote bootstraps. |
| 9 | TServer | Query ID for snapshot operations. |
| 10 | YCQL | Query ID for YCQL authentication request. |
| 11 | YSQL | Query ID for YSQL walsender process. |
| 12 | TServer | QueryID for xCluster poller thread. |

To obtain the IP address and location of a node where a query is being executed, use the `top_level_node_id` from the active session history view in the following command:

```sql
SELECT * FROM pg_catalog.yb_servers() WHERE uuid = <top_level_node_id>;
```

``` output
     host     | port | num_connections | node_type | cloud |  region   |    zone    | public_ip |               uuid
--------------+------+-----------------+-----------+-------+-----------+------------+-----------+----------------------------------
 10.9.111.111 | 5433 |               0 | primary   | aws   | us-west-2 | us-west-2a |           | 5cac7c86ba4e4f0e838bf180d75bcad5
```

## Wait events

The following describes the wait events available in the [active session history](#yb-active-session-history), along with their type and, where applicable, the auxiliary information (`wait_event_aux`) provided with that type. The events are categorized by wait event class. In the **Aux** column, **Tablet ID** and **Table ID** refer to the first 15 characters of the respective ID, and **Relation OID** refers to the OID of the relation the request is sent to. A YSQL read or write whose request covers more than one relation, such as the catalog prefetching done when a connection starts or a flush of buffered writes to a table and its indexes, has no relation OID.

### YSQL

These are the wait events introduced by YugabyteDB. Some of the following [wait events](https://www.postgresql.org/docs/15/monitoring-stats.html) inherited from PostgreSQL might also show up in the [yb_active_session_history](#yb-active-session-history) view.

#### TServerWait class

| Wait Event | Type | <div style="width:100px">Aux</div> | Description |
| :--------- | :--- |:--- | :---------- |
| TableRead | RPCWait | Relation OID | A YSQL backend is waiting for a table read from DocDB. |
| CatalogRead | RPCWait | Relation OID | A YSQL backend is waiting for a catalog read from master. |
| IndexRead | RPCWait | Relation OID | A YSQL backend is waiting for a secondary index read from DocDB.  |
| StorageFlush  | RPCWait | Relation OID | A YSQL backend is waiting for a table/index read/write from DocDB. |
| TableWrite  | RPCWait | Relation OID | A YSQL backend is waiting for a table write from DocDB. |
| CatalogWrite  | RPCWait | Relation OID | A YSQL backend is waiting for a catalog write from master. |
| IndexWrite | RPCWait | Relation OID | A YSQL backend is waiting for a secondary index write from DocDB.  |
| WaitingOnTServer | RPCWait | RPC name | A YSQL backend is waiting on TServer for an RPC. The RPC name is present on the wait event aux column.|
| TransactionCommit | RPCWait | | A YSQL backend is committing a transaction. |
| TransactionTerminate | RPCWait | | A YSQL backend is terminating/rolling back a transaction. |
| TransactionRollbackToSavepoint | RPCWait | | A YSQL backend is rolling back to a savepoint. |
| TransactionCancel | RPCWait | | A YSQL backend is canceling a transaction. |

For read and write events, `wait_event_aux` holds the relation OID as text. To get the relation name, cast it with `wait_event_aux::oid::regclass` while connected to the database that the sample's `ysql_dbid` column identifies, because an OID names a relation only in its own database. A secondary index read on a [colocated](../../../additional-features/colocation/) table is sent to the base table, so its sample reports the OID of the base table instead of the index. For an example, see [Find the catalog tables behind catalog reads](../../../explore/observability/active-session-history/#find-the-catalog-tables-behind-catalog-reads).

#### YSQLQuery class

| Wait Event | Type |  Description |
| :--------- | :--- | :---------- |
| OnCpu_Active | CPU | A YSQL backend is doing CPU work.|
| yb_ash_metadata | LWLock | A YSQL backend is waiting to update ASH metadata for a query. |
| YBParallelScanEmpty| IPC | A YSQL backend is waiting on an empty queue while fetching parallel range keys. |
| CopyCommandStreamRead| IO | A YSQL backend is waiting for a read from a file or program during COPY. |
| CopyCommandStreamWrite| IO | A YSQL backend is waiting for a write to a file or program during COPY. |
| YbAshCircularBuffer| LWLock | A YSQL backend is waiting for YugabyteDB ASH circular buffer memory access. |
| YbQueryDiagnostics| LWLock | A YSQL backend is waiting for YugabyteDB query diagnostics hash table memory access. |
| YbQueryDiagnosticsCircularBuffer| LWLock | A YSQL backend is waiting for YugabyteDB query diagnostics circular buffer memory access. |
| YBTxnConflictBackoff | Timeout | A YSQL backend is waiting for transaction conflict resolution with an exponential backoff. |

### YB-TServer

#### Common class

| Wait Event | Type |  Description |
| :--------- | :--- | :---------- |
| OnCpu_Passive | CPU | An RPC or task is waiting for a thread to pick it up. |
| OnCpu_Active | CPU | An RPC or task is being actively processed on a thread. |
| Idle | WaitOnCondition | The Raft log appender/sync thread is idle. |
| Rpc_Done | WaitOnCondition | An RPC is done and waiting for the reactor to send the response to a YSQL/YCQL backend. |
| RetryableRequests_SaveToDisk | DiskIO | The in-memory state of the retryable requests is being saved to the disk. |

#### TabletWait class

| Wait Event | Type | <div style="width:100px">Aux</div> | Description |
| :--------- | :--- | :-- | :---------- |
| MVCC_WaitForSafeTime | WaitOnCondition | Tablet ID | A read/write RPC is waiting for the safe time to be at least the desired read-time. |
| LockedBatchEntry_Lock | WaitOnCondition | Tablet ID | A read/write RPC is waiting for a DocDB row-level lock. |
| BackfillIndex_WaitForAFreeSlot | WaitOnCondition | Tablet ID | A backfill index RPC is waiting for a slot to open if there are too many backfill requests at the same time. |
| BackfillIndex_WaitToBackfillTablet | WaitOnCondition | Tablet ID | Waiting for an index backfill chunk to be processed. <br> Supported in v2026.1.2 or later. |
| CreatingNewTablet | DiskIO | Tablet ID | The CreateTablet RPC is creating a new tablet, this may involve writing metadata files, causing I/O wait. |
| SaveRaftGroupMetadataToDisk | DiskIO | Tablet ID | The Raft/tablet metadata is being written to disk, generally during snapshot or restore operations. |
| TransactionStatusCache_DoGetCommitData | RPCWait | Tablet ID | An RPC needs to look up the commit status of a particular transaction. |
| WaitForYSQLBackendsCatalogVersion | WaitOnCondition | Tablet ID | CREATE INDEX is waiting for YSQL backends to have up-to-date pg_catalog. |
| WriteSysCatalogSnapshotToDisk | DiskIO | Tablet ID | Writing initial system catalog snapshot during initdb.|
| DumpRunningRpc_WaitOnReactor | WaitOnCondition | Tablet ID | DumpRunningRpcs is waiting on reactor threads. |
| ConflictResolution_ResolveConficts | RPCWait | Tablet ID | A read/write RPC is waiting to identify conflicting transactions. |
| ConflictResolution_WaitOnConflictingTxns | WaitOnCondition | Tablet ID | A read/write RPC is waiting for conflicting transactions to complete. |
| ObjectLock_WaitInQueue | Lock | | An object (table) lock request is waiting in the YB-TServer's object lock wait queue for conflicting locks to be released. Object lock waits are not reported as `LockedBatchEntry_Lock`, which is for DocDB row-level locks. In earlier versions, they were not reported as lock waits: YSQL sampled the waiting backend as `OnCpu_Active`. |
| ObjectLock_WaitOnMaster | Lock | | A global object (table) lock request, such as a DDL's, is waiting on YB-Master, which acquires the lock on all YB-TServers. This includes waiting for conflicting locks to be released. |
| WaitForReadTime | WaitOnCondition | Tablet ID | A read/write RPC is waiting for the current time to catch up to [read time](../../../architecture/transactions/single-row-transactions/#safe-timestamp-assignment-for-a-read-request). |
| XCluster_WaitingForGetChanges | RPCWait | Target Tablet ID | An xCluster poller on the target universe is waiting for changes from the source universe. |
| RemoteBootstrap_StartRemoteSession | RPCWait | Tablet ID | A remote bootstrap client is waiting for a remote session to be started on the remote bootstrap server. |
| RemoteBootstrap_FetchData | RPCWait | Tablet ID | A remote bootstrap client is fetching data from a remote bootstrap server. |
| RemoteBootstrap_ReadDataFromFile | DiskIO | Tablet ID | A remote bootstrap server is reading data from a file. |
| RemoteBootstrap_RateLimiter | WaitOnCondition | Tablet ID | A remote bootstrap client is slowing down due to rate limiter throttling network access to remote bootstrap server. |
| RocksDB_CreateCheckpoint | DiskIO | Tablet ID | RocksDB is creating a database checkpoint. |
| Snapshot_CleanupSnapshotDir | DiskIO | Tablet ID | A snapshot operation is cleaning a snapshot directory. |
| Snapshot_RestoreCheckpoint | DiskIO | Tablet ID | A snapshot operation is restoring a database checkpoint. |
| Snapshot_WaitingForFlush | DiskIO | Tablet ID | A snapshot operation is waiting for flush. |

#### Consensus class

| Wait Event | Type | <div style="width:100px">Aux</div> | Description |
| :--------- | :--- |:--- | :---------- |
| WAL_Append | DiskIO | Tablet ID | A write RPC is persisting WAL edits. |
| WAL_Sync | DiskIO | Tablet ID | A write RPC is synchronizing WAL edits. |
| Raft_WaitingForReplication | RPCWait | Tablet ID | A write RPC is waiting for Raft replication. |
| Raft_WaitingForPipelinedReplication | RPCWait | Tablet ID | A WaitForAsyncWrite RPC is waiting for a pipelined write to be Raft replicated. <br> Supported in v2026.1.2 or later. |
| Raft_ApplyingEdits | WaitOnCondition/CPU | Tablet ID | A write RPC is applying Raft edits locally. |
| ConsensusMeta_Flush | DiskIO | Tablet ID | ConsensusMetadata is flushed, for example, during Raft term, configuration change, remote bootstrap, and so on. |
| ReplicaState_TakeUpdateLock | WaitOnCondition | Tablet ID | A write/alter RPC needs to wait for the ReplicaState lock to replicate a batch of writes through Raft. |
| WAL_Read | DiskIO | Tablet ID | An RPC is reading WAL. |

#### RocksDB class

| Wait Event | Type | <div style="width:100px">Aux</div> | Description |
| :--------- | :--- | :-- | :---------- |
| RocksDB_ReadBlockFromFile | DiskIO | Tablet ID | RocksDB is reading a block from a file. |
| RocksDB_OpenFile | DiskIO | Tablet ID | RocksDB is opening a file. |
| RocksDB_WriteToFile | DiskIO | Tablet ID | RocksDB is writing to a file. |
| RocksDB_Flush | CPU | Tablet ID | RocksDB is doing a flush. |
| RocksDB_Compaction | CPU | Tablet ID | RocksDB is doing a compaction. |
| RocksDB_PriorityThreadPoolTaskPaused | WaitOnCondition | Tablet ID | RocksDB pauses a flush or compaction task for another flush or compaction task with a higher priority. |
| RocksDB_CloseFile | DiskIO | Tablet ID | RocksDB is closing a file. |
| RocksDB_RateLimiter | WaitOnCondition | Tablet ID | RocksDB flush/compaction is slowing down due to rate limiter throttling access to disk. |
| RocksDB_WaitForSubcompaction | WaitOnCondition | Tablet ID | RocksDB is waiting for a compaction to complete. |
| RocksDB_NewIterator | DiskIO | Tablet ID | RocksDB is waiting for a new iterator to be created. |

#### VectorIndex class

| Wait Event | Type | <div style="width:100px">Aux</div> | Description |
| :--------- | :--- | :-- | :---------- |
| VectorIndex_Search | CPU | Tablet ID | The vector index is performing an approximate nearest neighbor search. <br> Supported in v2026.1.1.0 or later.|

### YCQL

#### YCQLQuery class

| Wait Event | Type | <div style="width:100px">Aux</div> | Description |
| :--------- | :--- |:--- | :---------- |
| YCQL_Parse | CPU  | | YCQL is parsing a query. |
| YCQL_Read | CPU | Table ID | YCQL is processing a read query.|
| YCQL_Write | CPU | Table ID | YCQL is processing a write query.  |
| YCQL_Analyze | CPU |  | YCQL is analyzing a query. |
| YCQL_Execute | CPU |  | YCQL is executing a query. |

#### Client class

| Wait Event | Type | Description |
| :--------- | :--- | :---------- |
| YBClient_WaitingOnDocDB | RPCWait | YB Client is waiting on DocDB to return a response. |
| YBClient_LookingUpTablet | RPCWait | YB Client is looking up tablet information from the master. |
| YBClient_WaitingForPipelinedWrites | RPCWait | YB Client is waiting for its pipelined writes to be Raft replicated before it can commit the transaction. <br> Supported in v2026.1.2 or later. |

## Limitations

Note that the following limitations are subject to change.

- ASH is available per node and is not aggregated across the cluster. To query ASH samples across every live YB-TServer, see [Cluster-wide database views](../../../explore/observability/cluster-wide-db-views/) (`gv$yb_active_session_history`).
- ASH is not available for [YB-Master](../../../architecture/yb-master/) processes.
- ASH is available for queries and a few background activities like compaction and flushes. ASH support for other background activities will be added in future releases.

<!-- While ASH is not available for most background activities such as backups, restore, remote bootstrap, CDC, tablet splitting. ASH is available for flushes and compactions.
Work done in the TServer process is tracked, even for remote-bootstrap etc. However, we do not collect them under a specific query-id of sorts.

copy/export done using scripts outside of the TServer process is not tracked.
-->

## Learn more

- Active Session History [examples](../../../explore/observability/active-session-history/#examples)
