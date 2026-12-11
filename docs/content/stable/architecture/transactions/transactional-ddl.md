---
title: Transactional DDL
headerTitle: Transactional DDL
linkTitle: Transactional DDL
description: How YugabyteDB rolls back DDL statements that run inside a transaction block.
menu:
  stable:
    identifier: architecture-transactional-ddl
    parent: architecture-acid-transactions
    weight: 305
type: docs
---

Data Definition Language (DDL) statements modify the structure of your data. PostgreSQL allows executing such statements within a transactional block and supports rolling them back as part of a transaction rollback. For two transactions undergoing conflicting DDLs, it also provides isolation guarantees by taking appropriate object locks during DDL processing.

YugabyteDB's transactional DDL provides similar guarantees for rolling back DDL operations done inside a transaction block. Because object locks are still under active development, isolation guarantees are weaker than in PostgreSQL. See [Limitations](#limitations).

{{<lead link="../../../explore/transactions/transactional-ddl/">}}
To try rolling back a DDL statement, see [Transactional DDL](../../../explore/transactions/transactional-ddl/).
{{</lead>}}

## Configure transactional DDL {#enable-transactional-ddl}

Starting in v2026.2, transactional DDL is enabled by default. In earlier versions, it is disabled by default.

The [yb-tserver](../../../reference/configuration/yb-tserver/#ysql-yb-ddl-transaction-block-enabled) flag `ysql_yb_ddl_transaction_block_enabled` controls transactional DDL. Transactional DDL and [table-level locks](../concurrency-control/#table-level-locks) depend on each other, so `ysql_yb_ddl_transaction_block_enabled` and `enable_object_locking_for_table_locks` must both be true or both be false.

When you upgrade a universe to v2026.2 or later, transactional DDL takes effect only after you [finalize the upgrade](../../../manage/upgrade-deployment/#a-finalize-phase).

To turn off transactional DDL on a running universe, first set `disable_global_object_locks` to true using a rolling restart. Then set `ysql_yb_ddl_transaction_block_enabled` and `enable_object_locking_for_table_locks` to false.

{{< warning title="Important" >}}

Logical replication slots created before v2026.2 must be prepared during the upgrade to v2026.2, whether or not you use transactional DDL. A slot that uses periodic publication detection and isn't paused before you finalize the upgrade becomes unusable, and you must drop it and re-snapshot. For the steps, see [Upgrade replication slots for transactional DDL](../../../manage/upgrade-logical-replication-transactional-ddl/).

Starting in v2026.2, CDC supports transactional DDL in both [logical replication](../../../additional-features/change-data-capture/using-logical-replication/advanced-topic/#transactional-ddl) (PostgreSQL) and the [gRPC protocol](../../../additional-features/change-data-capture/using-yugabytedb-grpc-replication/). In earlier versions, don't enable transactional DDL if you use CDC.

{{< /warning >}}

## Rollback capabilities

All DDLs supported in YugabyteDB provide the same rollback capabilities as PostgreSQL. These include DDLs on tables, indexes, roles, and materialized views.

Some DDL statements, such as DDLs on a database or tablespace, are disallowed in a transaction block in PostgreSQL, and are also disallowed in YugabyteDB.

Starting in v2026.2, after the upgrade is finalized, you can also use [savepoints](/stable/develop/learn/transactions/transactions-retries-ysql/#savepoints) in a transaction block that executes DDL statements. `ROLLBACK TO SAVEPOINT` rolls back the DDL statements executed after the savepoint, as in PostgreSQL. Savepoint support for DDL is controlled by the yb-tserver flag `ysql_yb_enable_ddl_savepoint_support`, which is enabled by default in v2026.2 and requires `ysql_yb_ddl_transaction_block_enabled`.

## Limitations

- [Concurrent DDLs](../../../best-practices-operations/administration/#concurrent-ddl-during-a-ddl-operation) on the same database are unsupported and will lead to conflict and read restart required errors. Your applications must handle these by retrying the statements.

- In versions earlier than v2026.2, [savepoints](/stable/develop/learn/transactions/transactions-retries-ysql/#savepoints) are unsupported for DDL statements. As a result, you cannot create a savepoint in a transaction block that has executed a DDL statement. Similarly, you cannot execute a DDL statement in a transaction block in which a savepoint has been created. Starting in v2026.2, savepoints are supported for DDL statements. For details, see [Rollback capabilities](#rollback-capabilities).

- In versions earlier than v2026.2, transactional DDL doesn't support CDC in both [logical replication](../../docdb-replication/cdc-logical-replication/) (PostgreSQL) and the [gRPC protocol](../../docdb-replication/change-data-capture/), and you must not enable transactional DDL if you are using CDC. For limitations of CDC with transactional DDL in v2026.2 and later, see [Transactional DDL](../../../additional-features/change-data-capture/using-logical-replication/advanced-topic/#transactional-ddl) in logical replication.
