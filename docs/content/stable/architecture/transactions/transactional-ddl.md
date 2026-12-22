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

Data Definition Language (DDL) statements modify the structure of your data. With transactional DDL, DDL statements that run inside a transaction block commit or roll back with the transaction, as in PostgreSQL. [Table-level locks](../concurrency-control/#table-level-locks) isolate these statements from concurrent transactions and from other DDL.

{{<lead link="../../../explore/transactions/transactional-ddl/">}}
To try rolling back a DDL statement, see [Transactional DDL](../../../explore/transactions/transactional-ddl/). For how schema changes interact with running transactions, see [Schema changes and concurrent workloads](../../../explore/transactions/ddl-concurrency/).
{{</lead>}}

## Enable transactional DDL

Transactional DDL is enabled by default in v2026.2 and later. It is controlled by the flag [ysql_yb_ddl_transaction_block_enabled](../../../reference/configuration/yb-tserver/#ysql-yb-ddl-transaction-block-enabled), and is always enabled or disabled together with table-level locks.

When you upgrade to v2026.2 from an earlier version, transactional DDL takes effect after the upgrade is finalized. Until then, each DDL statement runs in its own transaction.

In versions before v2026.2, transactional DDL is disabled by default. To enable it, set `ysql_yb_ddl_transaction_block_enabled` and `enable_object_locking_for_table_locks` to true on every YB-Master and YB-TServer.

## Rollback capabilities

All DDLs supported in YugabyteDB provide the same rollback capabilities as PostgreSQL. These include DDLs on tables, indexes, roles, and materialized views.

In v2026.2 and later, you can use [savepoints](../../../explore/ysql-language-features/advanced-features/savepoints/) in a transaction block that runs DDL. `ROLLBACK TO SAVEPOINT` undoes the DDL statements that ran after the savepoint.

Some DDL statements, such as DDLs on a database or tablespace, are disallowed in a transaction block in PostgreSQL, and are also disallowed in YugabyteDB.

## Concurrent DDL

In v2026.2.0, DDL statements in the same database run one at a time, even when they change unrelated tables. A second DDL waits for the first to finish. This restriction will be removed in a future release. See [DDL and DDL](../../../explore/transactions/ddl-concurrency/#ddl-and-ddl).
