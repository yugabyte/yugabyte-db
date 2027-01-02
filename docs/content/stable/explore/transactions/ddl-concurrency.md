---
title: Schema changes and concurrent workloads
headerTitle: Schema changes and concurrent workloads
linkTitle: Schema changes
description: How reads, writes, and schema changes interact when they run at the same time in YSQL.
headcontent: What happens when transactions and schema changes run at the same time
tags:
  other: ysql
menu:
  stable:
    identifier: ddl-concurrency
    parent: explore-transactions
    weight: 305
type: docs
---

YugabyteDB uses table-level locks to coordinate schema changes with running transactions, as PostgreSQL does. You can run schema changes (DDL) while applications read and write data (DML). Statements that would conflict wait for each other.

| Running at the same time | What happens |
| :--- | :--- |
| [Two transactions that read and write data](#dml-and-dml) | Table-level locks don't make them wait for each other. Conflicts on the same row are handled according to the isolation level. |
| [A transaction and a schema change on the same table](#dml-and-ddl) | The schema change waits for open transactions that are using the table. Statements that arrive later wait for the schema change, then run against the new schema. |
| [Two schema changes in the same database](#ddl-and-ddl) | The second waits for the first, even if they change unrelated tables. |
| Two schema changes in different databases | They run at the same time. They can wait for each other briefly when they commit. |

This behavior relies on [table-level locks](../explicit-locking/#table-level-locks) and [transactional DDL](../transactional-ddl/), which are both enabled by default. If you are upgrading from a version before v2026.2, see [Differences from earlier versions](#differences-from-earlier-versions).

## DML and DML

When two transactions conflict on the same row, the outcome depends on the isolation level and the concurrency control policy. See [Isolation levels](../isolation-levels/) and [Concurrency control](../../../architecture/transactions/concurrency-control/).

Every statement also takes a lock on each table it uses, as in PostgreSQL: reads take `ACCESS SHARE`, and writes take `ROW EXCLUSIVE`. These modes don't conflict with each other, so table-level locks never make reads and writes wait for one another. They matter only when a DDL or a `LOCK TABLE` statement needs a stronger lock on the table.

You can take table-level locks explicitly with [LOCK](../../../api/ysql/the-sql-language/statements/txn_lock/), using any of the PostgreSQL lock modes. A lock taken in one session blocks conflicting statements in sessions on every node in the cluster.

## DML and DDL

As in PostgreSQL, a DDL that needs an exclusive lock on a table waits for every open transaction that has read from or written to the table.

For example, create a table:

```sql
CREATE TABLE foo (k int PRIMARY KEY, v int);
```

Session 1 inserts a row and leaves its transaction open. Session 2 then tries to add a column.

Session 1:

```sql
BEGIN;
INSERT INTO foo VALUES (2, 2);
```

Session 2 (waits):

```sql
ALTER TABLE foo ADD COLUMN v1 int;
```

Session 1:

```sql
COMMIT;
```

When session 1 commits, the `ALTER TABLE` in session 2 completes.

While the `ALTER TABLE` is waiting, and while it runs, new statements on the same table queue behind it. As in PostgreSQL, this means that one long-running transaction can hold up a schema change, and the waiting schema change then holds up everything else on that table. Reads and writes on other tables are not affected.

### Which statements block what

YugabyteDB uses the PostgreSQL lock modes and conflict rules. For the full matrix, see [Table-level locks](https://www.postgresql.org/docs/15/explicit-locking.html#LOCKING-TABLES) in the PostgreSQL documentation. The following table shows what happens to reads and writes on a table while a DDL on the same table is waiting or running.

| Statement | Reads (`SELECT`) | Writes (`INSERT`, `UPDATE`, `DELETE`) |
| :--- | :--- | :--- |
| `ALTER TABLE` (most forms), `DROP TABLE`, `TRUNCATE` | Wait | Wait |
| `CREATE INDEX` | Proceed | Proceed |
| `CREATE INDEX` inside a transaction block, on a partitioned table, or with `NONCONCURRENTLY` | Proceed | Wait |
| `REFRESH MATERIALIZED VIEW` | Wait (on the view) | n/a |
| `REFRESH MATERIALIZED VIEW CONCURRENTLY` | Proceed | n/a |

In YugabyteDB, `CREATE INDEX` builds the index online by default, without the `CONCURRENTLY` keyword, so reads and writes continue during the build. It still waits for write transactions that were open when it started. Inside a transaction block or on a partitioned table, an index can't be built online; YugabyteDB builds it in the foreground. Inside a transaction block, it reports this with a notice:

```output
NOTICE:  making create index for table "foo" nonconcurrent
DETAIL:  Create index in transaction block cannot be concurrent.
HINT:  Consider running it outside of a transaction block. See https://github.com/yugabyte/yugabyte-db/issues/6240.
```

### Avoid long waits

Set a limit on how long a schema change can wait. Otherwise, a single idle transaction can stall a deployment, and the stalled DDL blocks other traffic on the table.

Set `lock_timeout` in the session that runs the migration:

```sql
SET lock_timeout = '5s';
ALTER TABLE orders ADD COLUMN note text;
```

If the lock isn't acquired in time, the statement fails with SQLSTATE `55P03`, and you can retry it:

```output
ERROR:  canceling statement due to lock timeout
```

When `lock_timeout` is not set, a statement waits for a lock for at most 10 minutes by default, and then fails with the same error. In PostgreSQL, the wait has no limit by default.

Other recommendations:

- Look for long-running and idle-in-transaction sessions before you start a schema change.
- Keep migration transactions short. Prefer several small transactions to one that holds locks on many tables.
- Make migration scripts retry on lock timeout and on deadlock errors.

### Deadlocks

If two transactions each hold a lock that the other needs, YugabyteDB aborts one of them. With a short `lock_timeout`, a schema change usually fails with the lock timeout error first. In both cases, roll back the whole transaction and retry it. See [Client-side retry](../../../develop/learn/transactions/transactions-retries-ysql/#client-side-retry).

### See what is waiting

Table locks appear in the [pg_locks](../../observability/pg-locks/) view with `locktype = 'relation'`. A waiting session has `granted = false`, and the `ybdetails` column lists the transactions that are blocking it.

By default, `pg_locks` hides locks held by recently started transactions. To see everything, set `yb_locks_min_txn_age` to `0` first:

```sql
SET yb_locks_min_txn_age = 0;

SELECT relation::regclass, mode, granted, ybdetails->'blocked_by' AS blocked_by
  FROM pg_locks
  WHERE locktype = 'relation' AND NOT granted;
```

## DDL and DDL

YugabyteDB runs schema changes in a database one at a time, even when they change unrelated tables. This is stricter than PostgreSQL, where DDL statements on unrelated tables can run at the same time.

When a second DDL starts while another DDL's transaction is still open, the second waits until the first commits or rolls back, and then runs against the result.

If the second statement no longer makes sense once the first has committed, it fails with the usual error. For example, if both sessions add a column named `a` to the same table, the second fails with:

```output
ERROR:  column "a" of relation "test" already exists
```

Schema changes in different databases can run at the same time. An open transaction that has run DDL in one database doesn't hold up DDL in another. DDLs can wait for each other briefly when they commit, because catalog changes are committed one at a time across the cluster.

The following statements don't take part in this ordering, and can run alongside other DDLs:

- `CREATE DATABASE`.
- DDL on temporary tables.
- `REFRESH MATERIALIZED VIEW CONCURRENTLY`.
- DDL replayed during a backup restore or database clone.
- `ANALYZE` run by the [Auto Analyze](../../../additional-features/auto-analyze/) service. An `ANALYZE` that you run yourself does wait its turn.
- Certain internal operations, such as the session cleanup done by `DISCARD`, temporary schema setup, and replication origin setup.

Role and privilege changes do take part, with some differences because roles are shared by all databases. See [Role and password changes](#role-and-password-changes).

### Long-running schema changes hold up other schema changes

A slow DDL delays every DDL queued behind it in the same database. The most common case is `CREATE INDEX` on a large table. Reads and writes on the table continue during the build, but other DDLs in the database, including those run by migration tools, wait while the index is backfilled. An online index build runs as several transactions, so DDLs on other tables can run between them.

A waiting DDL fails when it reaches its lock wait limit, which is 10 minutes by default. If the backfill takes longer than that, DDLs queued behind it can fail and need to be retried. See [Avoid long waits](#avoid-long-waits).

To keep deployments predictable:

- Apply schema changes from one session, or one migration job, at a time.
- Schedule large index builds separately from routine migrations.

### Schema changes and Auto Analyze

[Auto Analyze](../../../additional-features/auto-analyze/) doesn't wait for DDLs on other tables. It locks the table that it is analyzing, like an `ANALYZE` that you run yourself, so a DDL that changes the same table can wait for it. Setting `lock_timeout` for schema changes limits that wait.

### Role and password changes

Role and privilege changes, such as `CREATE ROLE`, `ALTER ROLE` (including password changes), `GRANT`, and `REVOKE`, are DDL.

They don't block queries or DML, and transactions that are open when a password or its `VALID UNTIL` time changes continue normally, in every database. A service that rotates passwords on its own schedule can do so while long-running transactions are open.

A role change takes its turn with other DDLs in the database that its session is connected to. It doesn't wait for open DDL transactions in other databases, or hold them up.

As in PostgreSQL, if two sessions change the same role at the same time, one of the changes can fail. Retry it.

## Roll back a schema change

DDL statements inside a transaction block are part of the transaction, so rolling back the transaction also undoes the schema change:

```sql
BEGIN;
CREATE TABLE test2 (k int PRIMARY KEY, v int);
ROLLBACK;

SELECT * FROM test2;
```

```output
ERROR:  relation "test2" does not exist
```

A migration tool can use this to apply a set of changes atomically: either every statement in the migration takes effect, or none does.

The same applies to permissions. To create an object and grant access to it as one unit, run both in a transaction. If any statement fails, the table is not left in place without its grants:

```sql
BEGIN;
CREATE TABLE invoices (id int PRIMARY KEY, amount numeric);
GRANT SELECT ON invoices TO reporting;
GRANT SELECT, INSERT, UPDATE ON invoices TO billing_app;
COMMIT;
```

Savepoints work with DDL. `ROLLBACK TO SAVEPOINT` undoes any DDL that ran after the savepoint. Table locks acquired before the savepoint are kept. Locks acquired after it are released at Repeatable Read and Serializable isolation, but at Read Committed they are kept until the transaction ends.

Keep the following in mind:

- A transaction that runs DDL holds its table locks, and its turn to run DDL in the database, until it commits or rolls back. A migration that runs many DDLs in one transaction blocks other sessions on all of those tables until it finishes.
- Statements that PostgreSQL doesn't allow in a transaction block, such as DDL on databases and tablespaces, are not allowed in YugabyteDB either.

For a walkthrough, see [Transactional DDL](../transactional-ddl/).

## Differences from earlier versions

In versions before v2026.2, table-level locks and transactional DDL are disabled by default. The following table compares the default behavior.

| Case | Before v2026.2 | v2026.2 and later |
| :--- | :--- | :--- |
| `LOCK TABLE` | Supports only `ACCESS SHARE` mode. | Supports all lock modes, across the cluster. |
| DML and DDL on the same table | The DDL proceeds. Open transactions that have written to the table can be aborted, and others using it can fail with a catalog or schema version mismatch error. Failed transactions must be retried. | The DDL waits for transactions using the table, and later statements wait for the DDL. |
| Two DDLs in the same database | One fails with a conflict error, and it is not always the one that started second. | The second waits for the first, then runs. |
| DDL inside `BEGIN` ... `COMMIT` | The DDL commits on its own, immediately. `ROLLBACK` does not undo it. | The DDL is part of the transaction. `ROLLBACK` and `ROLLBACK TO SAVEPOINT` undo it. |
| `ALTER ROLE` that does more than set a password, such as setting `VALID UNTIL` | Open transactions fail in every database. | Open transactions continue. |

The handling of row-level conflicts between transactions is the same in both.

### Upgrading

The v2026.2 behavior starts only after the upgrade is finalized. Until then, all transactions use the earlier behavior. A transaction that is open while the upgrade is being finalized keeps the earlier behavior until it ends.

If you can, avoid starting schema changes shortly before you finalize the upgrade, and wait until finalizing is complete.

If your applications or migration tools were built around the earlier behavior, review the following:

- Schema changes on a busy table: a DDL waits for open transactions instead of running immediately. Set `lock_timeout` in migration sessions, as described in [Avoid long waits](#avoid-long-waits).
- Retries: keep your existing retry logic. A waiting statement can fail on a lock timeout or a deadlock.
- Parallel migrations in one database: overlapping DDLs wait for each other, so running them in parallel gains no time.
- DDL inside a transaction block: a migration tool that wraps DDL in `BEGIN` ... `COMMIT` gets atomic behavior. If it relied on each DDL committing immediately, review it.

## Limitations

- Schema changes in the same database run one at a time. See [DDL and DDL](#ddl-and-ddl).

## Learn more

- [Explicit locking](../explicit-locking/)
- [Transactional DDL](../transactional-ddl/)
- [Table-level locks architecture](../../../architecture/transactions/concurrency-control/#table-level-locks)
