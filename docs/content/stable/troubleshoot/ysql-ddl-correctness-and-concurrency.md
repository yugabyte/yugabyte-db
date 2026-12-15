---
title: DDL correctness and concurrency issues
linkTitle: DDL correctness and concurrency
description: Find and resolve DDL lock waits, slow or failed index builds, and mismatches between the PostgreSQL catalog and DocDB.
menu:
  stable:
    identifier: troubleshoot-ysql-ddl-correctness-and-concurrency
    parent: troubleshoot
    weight: 310
type: docs
---

This page describes how to troubleshoot DDL in YSQL. For how DDL works, see [DDL correctness and concurrency](../../architecture/transactions/ddl-correctness-and-concurrency/).

Most sections apply when [table-level locks](../../architecture/transactions/concurrency-control/#table-level-locks) are enabled.

## DDL atomicity

These issues concern [DDL atomicity](../../architecture/transactions/ddl-correctness-and-concurrency/#atomicity-of-a-single-ddl): the DDL verifier on YB-Master, and the match between the PostgreSQL catalog and DocDB.

### A DDL's verification doesn't finish

After a DDL's transaction ends, the [DDL verifier](../../architecture/transactions/ddl-correctness-and-concurrency/#atomicity-of-a-single-ddl) on YB-Master finishes the DocDB change. While it works on a table, you see the following:

- With table-level locks, YB-Master holds the DDL's table locks until the verifier finishes. Statements that need a conflicting lock on the table wait behind a DDL whose transaction has ended. Another DDL on the table therefore waits instead of failing. The held locks include the DDL's `EXCLUSIVE` lock on `pg_yb_catalog_version`, so a DDL on any other table that increments the catalog version waits too. In `pg_locks`, these waits show the ended DDL's transaction in `blocked_by`.
- Without table-level locks, another DDL on the table fails with an error such as `DDL transaction ... cannot continue as table ... is undergoing DDL transaction verification for ...`. You can retry it.
- A backup or a point-in-time restore fails with `Table ... is undergoing DDL verification, retry later`. These take no table locks, so this happens in both modes. You can retry them.

#### Check whether verification is still running

Open the **Tables** page of the YB-Master UI (`http://<master-host>:7000/tables`), and click the table. While the DDL verifier has work left on the table, the page shows **Verifying Ysql DDL Transaction**. It also shows the DDL operations that the verifier works on. The YB-Master log records each step. The first is `Enqueuing table for DDL transaction Verification`, and the last is `Erasing DDL Verification state`.

If verification doesn't finish, contact {{% support-general %}}.

### The PostgreSQL catalog and DocDB don't match

[DDL atomicity](../../architecture/transactions/ddl-correctness-and-concurrency/#atomicity-of-a-single-ddl) keeps the PostgreSQL catalog and DocDB in line. When they don't match, use the following steps.

#### Signs of a mismatch

Each of the following can mean that the PostgreSQL catalog and DocDB don't match:

- A DDL's verification doesn't finish: a backup keeps failing with `undergoing DDL verification`, or statements keep waiting behind a DDL whose transaction ended long ago. See [A DDL's verification doesn't finish](#a-ddl-s-verification-doesn-t-finish).
- A query fails with `column "c" does not exist`, but `ALTER TABLE ... ADD COLUMN c` fails with `The column already exists`.
- A restore from a backup fails with `YSQL table not found: <table_name>_temp_old`.
- Every statement on a table fails with `OBJECT_NOT_FOUND`, but `\d` still shows the table.
- YugabyteDB Anywhere raises the DDL Atomicity health check alert.

#### Detect a mismatch

[TA-22802](../../releases/techadvisories/ta-22802/) provides a script, which you run on the YB-Master leader node. The script compares the tables and columns in DocDB with the PostgreSQL catalog in each database. It reports three kinds of problem:

- A table that exists only in DocDB.
- A table whose name is different in DocDB.
- A column that exists only in DocDB.

YugabyteDB Anywhere does the same comparison in its DDL Atomicity health check. On YugabyteDB Aeon, you can't sign in to the YB-Master nodes to run the script, so contact {{% support-general %}}.

#### Rule out false positives

A running DDL changes the catalog and DocDB at different times. The check can therefore report a mismatch that doesn't exist. Before you act on a report:

1. Find out if a DDL was running when the check ran. Some DDLs create a DocDB table that appears in the catalog only when the DDL commits. Examples are a table rewrite (such as `ALTER TABLE ... ALTER COLUMN ... TYPE`), a non-concurrent `CREATE INDEX`, `REFRESH MATERIALIZED VIEW`, and `CREATE TABLE ... AS`. An open transaction block that created a table has the same effect. To find these, query `pg_stat_activity` for long-running DDL, and for sessions in the `idle in transaction` state.
1. Run the check again when no DDL runs. A mismatch from a DDL in progress goes away.

Don't delete a DocDB table only because the check reports it as orphaned. A false report can name a table that is still in use.

#### Fix a mismatch

TA-22802 describes how to fix two kinds of mismatch. See [its mitigation steps](../../releases/techadvisories/ta-22802/#issue-mitigaton) for:

- A table name that breaks restores (`<table_name>_temp_old`).
- A column that exists only in DocDB.

For any other mismatch, contact {{% support-general %}}. Examples are a table that stays in DDL verification, an orphaned table that you confirmed, and `OBJECT_NOT_FOUND` on a table in the catalog. These fixes change the YB-Master metadata or the PostgreSQL catalog directly.

## Table-level locks

These issues concern [table-level locks](../../architecture/transactions/ddl-correctness-and-concurrency/#isolation-table-level-locks), which isolate DDL from other statements.

### A statement waits behind a DDL

A DDL waits for every running transaction that holds a conflicting lock on the table, on any node. While the DDL waits, new statements on the table wait behind it. A common cause is a long-running or idle transaction that read the table before the DDL started.

#### Find the blocking transaction

Connect to the database that contains the table. Run the following on any node. `pg_locks` hides transactions younger than [yb_locks_min_txn_age](../../explore/observability/pg-locks/#yb-locks-min-txn-age), so the query sets it to 0 first.

```sql
SET yb_locks_min_txn_age = 0;

SELECT l.relation::regclass, l.mode, l.granted,
       l.ybdetails->>'transactionid' AS txn,
       l.ybdetails->'blocked_by' AS blocked_by
FROM pg_locks l
JOIN pg_class c ON c.oid = l.relation
WHERE l.locktype = 'relation'
  AND c.relnamespace <> 'pg_catalog'::regnamespace
ORDER BY l.granted DESC;
```

For example, a DDL waits for a transaction that read `t1`:

```output
 relation |        mode         | granted |                 txn                  |                blocked_by
----------+---------------------+---------+--------------------------------------+------------------------------------------
 t1       | AccessShareLock     | t       | 1c25e511-618f-4688-8f0f-f5dcd4bbb515 | null
 t1_pkey  | AccessShareLock     | t       | 1c25e511-618f-4688-8f0f-f5dcd4bbb515 | null
 t1       | AccessExclusiveLock | f       | c4f39ca6-ec84-44ff-8bef-ea6825b7e17d | ["1c25e511-618f-4688-8f0f-f5dcd4bbb515"]
```

Follow `blocked_by` to a transaction that holds its lock and doesn't wait itself.

Note the following:

- `pg_locks` requires superuser or membership in the `yb_db_admin` role. It shows only locks in the current database.
- `pg_locks` doesn't show a transaction that is blocked on its first statement. It also doesn't show a `CREATE INDEX` that waits for older transactions to finish.
- To see waits as they happen, use [Active Session History](../../launch-and-manage/monitor-and-alert/active-session-history-monitor/). The wait events `ObjectLock_WaitInQueue` and `ObjectLock_WaitOnMaster` show table lock waits.

#### Find the session

`pg_stat_activity` shows only the sessions on the node that you are connected to. Run the following on each node until you find the transaction:

```sql
SELECT pid, yb_backend_xid, now() - xact_start AS xact_age, state, query
FROM pg_stat_activity
WHERE yb_backend_xid = '<txn>';
```

To search every node at once, query `gv$pg_stat_activity`. This requires two things: the `yb_enable_global_views` parameter, which only a superuser can set, and membership in `pg_read_all_stats`.

Without superuser or `pg_read_all_stats`, `pg_stat_activity` hides the query, state, and start times of other users' sessions. It still shows `pid` and `yb_backend_xid`. `yb_db_admin` doesn't include `pg_read_all_stats`.

If no session on any node has the transaction, the transaction has ended. If it ran DDL, YB-Master can still hold its table locks. See [A DDL's verification doesn't finish](#a-ddl-s-verification-doesn-t-finish).

#### End the session

Run `pg_terminate_backend(pid)` on the node that hosts the session. `pg_cancel_backend` doesn't interrupt a statement while it waits for a table lock. The cancel takes effect only after the wait ends.

Don't end a DDL while it waits for a lock. This can leave the lock held on every node until the DDL's lock wait would have timed out ([#38442](https://github.com/yugabyte/yugabyte-db/issues/38442)). End the transaction that the DDL waits for instead.

If the session ran DDL in a transaction block and is now idle, it holds the DDL's table locks until it ends. To prevent this, set `idle_in_transaction_session_timeout`.

### Bound how long statements wait

By default, each lock wait ends after 10 minutes (`ysql_client_read_write_timeout_ms`). The statement then fails with the following error (SQLSTATE `55P03`):

```output
ERROR:  canceling statement due to lock timeout
```

Set a short `lock_timeout`, such as a few seconds, for sessions that run DDL, for example in your migration tool. A DDL that can't get its lock then fails quickly with `55P03`, and the statements queued behind it continue. Retry the DDL later. `lock_timeout` applies to each lock that the DDL takes.

Some DDLs do long work after they take their locks, such as an index backfill or a table rewrite. For these, use `lock_timeout` and not `statement_timeout`. `statement_timeout` also limits the work.

Before you run DDL, look for long-running and idle-in-transaction sessions.

### CREATE INDEX

These issues concern [CREATE INDEX](../../architecture/transactions/ddl-correctness-and-concurrency/#create-index).

#### CREATE INDEX is slow or fails

- **The build waits for a long time before the backfill.** A transaction that wrote to the table is still open. It can be idle in a transaction block. Find it as described in [A statement waits behind a DDL](#a-statement-waits-behind-a-ddl), and commit or end it. After an upgrade, transactions that started before you finalized the upgrade also delay the build.
- **Follow the progress.** Query `pg_stat_progress_create_index` on the node where the build started. See [Create indexes and track the progress](../../explore/ysql-language-features/indexes-constraints/index-backfill/).
- **The backfill fails with `Index backfill read of the indexed table failed: Snapshot too old ...`.** The backfill reads the table at a fixed time, and it ran longer than the history that the table keeps. Drop the invalid index. On every YB-TServer, set `timestamp_history_retention_interval_sec` to more than the expected build time, and reset it after the build. Then run `CREATE INDEX` again. A nonconcurrent build can fail the same way; see [CREATE INDEX](../../api/ysql/the-sql-language/statements/ddl_create_index/#concurrent-index-creation).
- **The build failed.** A failed online build can leave an invalid index. `\d` shows it as `INVALID`, and `pg_index.indisvalid` is false. Drop it with `DROP INDEX`, and build it again. For a partitioned table, see [Partitioned indexes](../../api/ysql/the-sql-language/statements/ddl_create_index/#partitioned-indexes).
- **Without table-level locks, the build fails with `timed out waiting for postgres backends to catch up`.** A session in the database didn't reach the new catalog version within `yb_wait_for_backends_catalog_version_timeout`. The error's hint gives a `pg_stat_activity` query that finds these sessions. Run it on every node. End those sessions, or wait for their transactions to finish. If the failed build left an invalid index, drop it. Then run `CREATE INDEX` again.
- **Check that an index matches its table.** Run [`yb_index_check()`](../../api/ysql/exprs/func_yb_index_check/) on the index. It reports missing, spurious, and inconsistent index rows.

## Catalog cache consistency

These issues concern [catalog cache consistency](../../architecture/transactions/ddl-correctness-and-concurrency/#catalog-cache-consistency-postgresql-catalog-mode): how each session's cached catalog picks up DDL that other sessions commit.

### Errors without table-level locks

Without table-level locks, a DML statement and a DDL don't wait for each other. A running transaction fails with a `40001` error when another session commits a breaking change in the same database, or changes the DocDB schema of a table that the transaction uses. The error is one of the following:

```output
ERROR:  The catalog snapshot used for this transaction has been invalidated
ERROR:  schema version mismatch for table ...
```

YSQL retries the statement automatically where it can. Otherwise, retry the transaction from the application. To stop these errors, enable [table-level locks](../../architecture/transactions/concurrency-control/#table-level-locks): statements then wait for a conflicting DDL instead of failing.

### A transaction block doesn't see another session's DDL

Without table-level locks, YSQL uses [legacy mode](../../architecture/transactions/ddl-correctness-and-concurrency/#legacy-mode). A transaction block keeps the catalog that it started with. When another session commits a DDL while the block runs, the block sees it in one of two ways:

- A [breaking change](../../architecture/transactions/ddl-correctness-and-concurrency/#legacy-mode) in the database makes the block's next statement fail with a `40001` error. A change to the DocDB schema of a table does the same to the block's next statement on that table. See [Errors without table-level locks](#errors-without-table-level-locks).
- Any other DDL doesn't reach the block until it ends. Statements in the block run as if the DDL hadn't happened, with no error. For example, an `INSERT` doesn't fire a trigger that another session created after the block started.

To fix this:

- End the transaction block. The next transaction picks up the DDL.
- While you run DDL, keep transaction blocks on the affected tables short.
- Enable [table-level locks](../../architecture/transactions/concurrency-control/#table-level-locks). A statement then picks up committed DDL each time it takes a table lock, including inside a transaction block.

### A query after DDL in the same transaction block runs without parallel workers

`EXPLAIN (ANALYZE)` shows `Workers Launched: 0` under a `Gather` node that planned workers. This is expected. Parallel workers use legacy mode, so they can't see DDL that their transaction hasn't committed yet. A query that runs after a DDL in the same transaction block therefore runs without parallel workers ([#36825](https://github.com/yugabyte/yugabyte-db/issues/36825)). To use parallel workers, commit the DDL first, and run the query in a new transaction.

## Transactional DDL

These issues concern [DDL in a transaction block](../../architecture/transactions/ddl-correctness-and-concurrency/#ddl-in-a-transaction-block).

### A DDL fails and isn't retried

Outside a `READ COMMITTED` transaction block, YSQL doesn't retry a statement that changed the catalog. For why, see [DDL in a transaction block](../../architecture/transactions/ddl-correctness-and-concurrency/#ddl-in-a-transaction-block). YSQL adds the following to the error message:

```output
query layer retry isn't possible because the statement changed the catalog (for example, it ran DDL), and retrying it would redo that without aborting the failed attempt
```

Retry the whole transaction from the application.

### A replication slot fails with transactional DDL

Reading from a logical replication slot fails with `Replication slot ... is unusable with transactional DDL replication, as it wasn't paused for conversion to an implicit slot. Create a new replication slot`. The slot existed before the cluster enabled transactional DDL. `yb-admin prepare_replication_slots_for_transactional_ddl` converts such a slot only if the upgrade paused it, and otherwise marks it unusable. The slot can't be repaired. Create a new replication slot, and point your consumer at it.
