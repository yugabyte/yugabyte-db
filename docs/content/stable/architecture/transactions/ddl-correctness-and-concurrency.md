---
title: DDL correctness and concurrency
headerTitle: DDL correctness and concurrency
linkTitle: DDL correctness and concurrency
description: How YSQL gives DDL the same transactional guarantees as PostgreSQL, and how DDL runs alongside other statements.
menu:
  stable:
    identifier: architecture-ddl-correctness-and-concurrency
    parent: architecture-acid-transactions
    weight: 306
type: docs
---

YSQL gives DDL the same guarantees as PostgreSQL. A DDL rolls back with its transaction. It takes table locks, which isolate it from conflicting DML statements and DDLs and make them run one after another. It becomes visible to other sessions when its transaction commits. Because YSQL stores data in DocDB and caches the catalog on every node, each guarantee depends on a YugabyteDB feature:

| Guarantee | What it means for a DDL | Provided by |
| :-------- | :---------------------- | :---------- |
| Atomicity of a single DDL | A DDL that fails leaves no partial change. The DocDB table schema matches the latest committed PostgreSQL catalog. | [DDL atomicity](#atomicity-of-a-single-ddl) |
| Atomicity of a transaction block | A DDL commits or rolls back with the transaction block that issued it. | [Transactional DDL](#ddl-in-a-transaction-block) {{<tags/feature/ga>}} |
| Isolation | A DML statement that runs while a DDL changes its table sees the whole table either before or after the DDL, never a mix. Two DDLs on the same table run one after the other. Conflicting statements wait for each other. | [Table-level locks](#isolation-table-level-locks) {{<tags/feature/ga>}} |
| Catalog cache consistency | Each session caches the catalog. After a statement takes its table locks, it invalidates the cached entries that other DDLs changed. A DDL therefore always works on the latest catalog. | [Invalidation messages and catalog snapshots](#catalog-cache-consistency-invalidation-messages-and-catalog-snapshots) |

{{< warning title="Caution: transactional DDL is one of these features" >}}
The name "transactional DDL" refers only to running DDL in a transaction block. The DDL then commits or rolls back with the block. Isolation comes from table-level locks. Catalog cache consistency comes from invalidation messages and catalog snapshots.
{{< /warning >}}

Two other features let DDL run alongside other statements:

| Concurrency | What it means for a DDL | Provided by |
| :---------- | :---------------------- | :---------- |
| DDL alongside reads and writes | Table-level locks isolate a DDL from reads and writes by making them wait. An online schema change makes them wait only briefly, or not at all. | [Online schema changes](#online-schema-changes) |
| DDL alongside other DDL | DDLs on unrelated objects in the same database can run at the same time. DDLs in different databases always can. | [Concurrent DDL](#concurrent-ddl) {{<tags/feature/ga>}} |

You enable and disable table-level locks and transactional DDL together. A YB-TServer doesn't start with only one of them enabled. Table-level locks also require invalidation messages (`ysql_yb_enable_invalidation_messages`), which keep the catalog cache consistent. When these features are disabled, YSQL uses [legacy mode](#legacy-mode). Each DDL then runs in its own separate transaction, and there is no transactional DDL. See [Upgrades / feature control](#upgrades--feature-control).

{{< warning title="Prefer online schema changes" >}}
With table-level locks, reads and writes wait for a conflicting DDL, so a blocking DDL can hold them up for as long as it holds or waits for its lock. Use [online schema changes](#online-schema-changes) where you can.
{{< /warning >}}

## Atomicity of a single DDL

A YSQL table has two parts:

- Its definition in the PostgreSQL catalog, such as its rows in `pg_class` and `pg_attribute`. DocDB stores the catalog in ordinary transactional tables. These rows therefore commit or roll back with the YSQL transaction that runs the DDL.
- Its DocDB table: the tablets that hold its data, and the schema that they use. YB-Master creates, alters, and drops DocDB tables in its own metadata. These changes aren't part of the YSQL transaction that runs the DDL.

Unlike the PostgreSQL catalog, the DocDB table schema isn't multi-version (MVCC). A DocDB table has one current schema, and a DDL changes it in place. The YSQL transaction therefore can't commit or roll back the change. A DDL that fails could leave the DocDB table different from the catalog. DDL atomicity prevents this. The flag [`ysql_yb_ddl_rollback_enabled`](../../../reference/configuration/yb-tserver/#ysql-yb-ddl-rollback-enabled) controls it.

When a DDL changes a DocDB table, YB-Master records the DDL's transaction on the table. After the transaction ends, a background task on YB-Master, the DDL verifier, completes the DocDB change. Until it finishes, the DocDB table can differ from the committed catalog. For example, if an `ALTER TABLE ... ADD COLUMN c` aborts, the catalog has no column `c`, but the DocDB table keeps `c` until the verifier removes it.

What the verifier does depends on two things: whether the transaction committed or aborted, and the kind of DDL.

- Some DDLs change DocDB at once, because the change can be undone. Examples are `CREATE TABLE` and `ALTER TABLE ... ADD COLUMN`. If the transaction aborts, the verifier rolls the change back. It drops the new DocDB table, or it restores the previous schema. If the transaction commits, the verifier has nothing to do.
- Other DDLs only mark the table or column for deletion, because the change can't be undone. Examples are `DROP TABLE` and `ALTER TABLE ... DROP COLUMN`. If the transaction commits, the verifier rolls the change forward. It drops the DocDB table, or it removes the column. If the transaction aborts, the verifier clears the deletion mark, and the data stays.

When the verifier finishes, the DocDB table matches the latest committed version of the catalog.

For example, `CREATE TABLE` runs as follows:

1. The DDL inserts the table's rows into `pg_class` and `pg_attribute` in its transaction. It asks YB-Master to create the DocDB table. YB-Master creates the DocDB table at once, and records the transaction on it.
1. The transaction commits or aborts. The session reports the result to YB-Master, and waits for the verifier to finish. If the report is lost, YB-Master gets the result from the transaction's status.
1. If the transaction committed, the verifier clears the recorded transaction and keeps the DocDB table. If it aborted, the verifier drops the DocDB table.

Some forms of `ALTER TABLE` can't change a table in place. These do a table rewrite, as in PostgreSQL. A table rewrite writes a new copy of the table's data with the new definition. The table then uses the new copy. Two examples are:

- Changing the type of a column, when the new type stores values differently.
- Adding a column with a volatile default, such as `random()`.

For details, see the notes in [ALTER TABLE](https://www.postgresql.org/docs/15/sql-altertable.html#SQL-ALTERTABLE-NOTES) in the PostgreSQL documentation. To rewrite a table, YSQL creates a new DocDB table, copies the rows into it, and points the table at it. YSQL also rewrites the table for `ADD PRIMARY KEY` and `DROP PRIMARY KEY`, because DocDB organizes a table by its primary key.

The following table shows what the verifier does for each kind of DDL:

| DDL | While the transaction runs | After commit | After abort |
| :-- | :------------------------- | :----------- | :---------- |
| `CREATE TABLE`, `CREATE INDEX` | DocDB table created | Recorded transaction cleared | DocDB table dropped |
| `DROP TABLE`, `DROP INDEX` | DocDB table marked for deletion, not dropped | DocDB table dropped | Deletion mark cleared, table kept |
| `ALTER TABLE` that doesn't rewrite the table | New DocDB schema applied, previous schema saved; dropped columns only marked for deletion | Marked columns removed | Previous schema and name restored |
| `ALTER TABLE` that rewrites the table, such as `ALTER COLUMN ... TYPE` or `ADD PRIMARY KEY` | New DocDB table created and filled; old DocDB table marked for deletion, not dropped | Old DocDB table dropped | New DocDB table dropped, old table kept |

If YB-Master fails over during verification, the new YB-Master leader finds the recorded transactions. It then runs the verifier again.

For the flags that control DDL atomicity and the verifier, see [DDL atomicity flags](../../../reference/configuration/yb-master/#ddl-atomicity-flags).

{{<lead link="../../../troubleshoot/ysql-ddl-correctness-and-concurrency/#a-ddl-s-verification-doesn-t-finish">}}
To troubleshoot DDL verification, see [A DDL's verification doesn't finish](../../../troubleshoot/ysql-ddl-correctness-and-concurrency/#a-ddl-s-verification-doesn-t-finish).
{{</lead>}}

## DDL in a transaction block

{{<tags/feature/ga>}} [Transactional DDL](../transactional-ddl/) runs a DDL in the transaction block that issued it, as in PostgreSQL:

- The rest of the transaction sees the DDL's changes. Other sessions see them only after the transaction commits.
- `ROLLBACK` undoes the DDL. `ROLLBACK TO SAVEPOINT` undoes the DDL that ran after the savepoint.
- The DDL holds its table locks until the transaction ends. Other statements on those tables wait until the block commits or rolls back. Keep such transaction blocks short.

A transaction block can mix DDL and DML. All of its statements commit or roll back together. For example:

```sql
BEGIN;
CREATE TABLE orders (id int PRIMARY KEY, total numeric);
INSERT INTO orders VALUES (1, 10);
ALTER TABLE customers ADD COLUMN tier text;
UPDATE customers SET tier = 'gold' WHERE id = 1;
ROLLBACK;
```

After the `ROLLBACK`, `orders` doesn't exist, `customers` has no `tier` column, and no row has changed. If the block ends with `COMMIT`, all four changes take effect together.

Without transactional DDL, each DDL commits on its own when it finishes, even inside a transaction block. A later `ROLLBACK` doesn't undo it. In the preceding example, the `ROLLBACK` undoes the `INSERT` and the `UPDATE`. But `orders` and the `tier` column remain.

[DDL atomicity](#atomicity-of-a-single-ddl) also applies to the DDLs in a transaction block. YB-Master records the block's transaction on each DocDB table that the block's DDLs change. After the block commits or rolls back, the DDL verifier runs as it does for a single DDL.

{{<lead link="../../../troubleshoot/ysql-ddl-correctness-and-concurrency/#end-the-session">}}
To troubleshoot a transaction block that holds DDL locks, see [End the session](../../../troubleshoot/ysql-ddl-correctness-and-concurrency/#end-the-session).
{{</lead>}}

## Isolation: table-level locks

Two statements can run at the same time on the same table in three combinations: two DML statements, a DML statement and a DDL, or two DDLs. A DDL changes both the PostgreSQL catalog and the DocDB table schema while sessions on other nodes use them. YSQL must therefore keep the DML and the DDL from seeing different versions of the table. {{<tags/feature/ga>}} Table-level locks provide this isolation.

### PostgreSQL table locks

PostgreSQL protects the catalog with table locks. Most statements take a lock on each table that they use, and hold it until their transaction ends. Some statements take no lock on the table. Examples are `GRANT` and `REVOKE`, which change only the catalog rows for the table's privileges.

For the lock modes and which of them conflict, see [Explicit Locking](https://www.postgresql.org/docs/15/explicit-locking.html#LOCKING-TABLES) in the PostgreSQL documentation.

### Table-level locks in YSQL

YSQL takes the same table locks as PostgreSQL, across the cluster. The [table-level locks](../concurrency-control/#table-level-locks) page describes which modes a session takes only on its own node and which it takes on every node. The following table lists the modes that common statements take:

| Lock mode | Typical statements |
| :-------- | :----------------- |
| `ACCESS SHARE`, `ROW SHARE`, `ROW EXCLUSIVE` | `SELECT`, `INSERT`, `UPDATE`, `DELETE`, `SELECT ... FOR UPDATE`, `CREATE VIEW` (`ACCESS SHARE` on the base table) |
| `SHARE UPDATE EXCLUSIVE` | `CREATE INDEX` outside a transaction block, `ANALYZE`, `COMMENT ON` |
| `SHARE` | `CREATE INDEX NONCONCURRENTLY`, `CREATE INDEX` in a transaction block, `LOCK TABLE ... IN SHARE MODE` |
| `SHARE ROW EXCLUSIVE` | `ALTER TABLE ... ADD FOREIGN KEY`, `CREATE TRIGGER` |
| `EXCLUSIVE` | `REFRESH MATERIALIZED VIEW CONCURRENTLY` |
| `ACCESS EXCLUSIVE` | `ALTER TABLE ... ADD`, `DROP`, or `RENAME COLUMN`, `ALTER COLUMN ... SET DEFAULT`, `ALTER TABLE ... RENAME`, `DROP TABLE`, `TRUNCATE`, `REFRESH MATERIALIZED VIEW` |

Every DDL that increments the catalog version also takes an `EXCLUSIVE` lock on the `pg_yb_catalog_version` table when it commits. Each such DDL is tied to a catalog version. The lock makes the increments run one at a time, so each DDL reads the latest version before it increments it. The lock is cluster-wide, so these commits wait for each other across all databases. A DDL holds the lock from its commit until YB-Master releases the DDL's locks.

Not only DDLs take cluster-wide locks. For example, a transaction that runs `LOCK TABLE t IN SHARE MODE` blocks writes to `t` on every node until it ends.

Each combination behaves as follows:

- **DML and DML**: Reads and writes take only node-local modes. They never wait for each other on table locks. Row-level conflicts work as described in [Concurrency control](../concurrency-control/).
- **DML and DDL**: A DDL waits for conflicting statements that run on any node. Statements wait for a conflicting DDL.
- **DDL and DDL**: Two DDLs on the same table wait for each other. Two DDLs on unrelated tables don't wait for each other, except for the `pg_yb_catalog_version` lock at commit. See [Concurrent DDL](#concurrent-ddl).

Table-level locks in YSQL differ from PostgreSQL in the following ways:

- A lock wait ends after 10 minutes by default (`ysql_client_read_write_timeout_ms`), with a `55P03` error. In PostgreSQL, a lock wait has no limit unless you set `lock_timeout` or `statement_timeout`.
- `pg_cancel_backend` doesn't interrupt a statement while it waits for a table lock. The cancel takes effect only after the wait ends. In PostgreSQL, a cancel ends the wait at once.
- YB-Master holds a DDL's table locks until the [DDL verifier](#atomicity-of-a-single-ddl) finishes. Until then, the DocDB table can differ from the committed catalog. Statements on the changed tables therefore wait, even after the DDL's transaction ends. The held locks include the DDL's `EXCLUSIVE` lock on `pg_yb_catalog_version`, so every other DDL that increments the catalog version also waits. A slow or stuck verification looks like an ordinary lock wait. A DDL that changes no DocDB table, such as `CREATE VIEW`, has nothing to verify. YB-Master releases its locks as soon as its transaction ends.
- Every node that hosts PostgreSQL sessions needs a live [YSQL lease](../concurrency-control/#ysql-lease-mechanism) from the YB-Master leader. YB-Master sends cluster-wide locks only to nodes with a live lease. A node that loses its lease ends all its PostgreSQL sessions, and it can't serve statements until it gets a lease again. A DDL therefore doesn't wait for a node that YB-Master can't reach. That node also can't run a statement that the DDL's locks should block.

{{<lead link="../../../troubleshoot/ysql-ddl-correctness-and-concurrency/#a-statement-waits-behind-a-ddl">}}
To troubleshoot statements that wait behind a DDL, see [A statement waits behind a DDL](../../../troubleshoot/ysql-ddl-correctness-and-concurrency/#a-statement-waits-behind-a-ddl).
{{</lead>}}

### CREATE INDEX

By default, `CREATE INDEX` builds the index online, as PostgreSQL's `CREATE INDEX CONCURRENTLY` does. Reads and writes on the table continue while it runs. For how the build works, see [Index backfill](../../../explore/ysql-language-features/indexes-constraints/index-backfill/).

An online build must put every write to the table either into the index or into the data that the backfill reads. A transaction that started writing before the index existed doesn't know about the index, so its writes don't maintain it. The build therefore adds the index to the catalog first, and then waits for these older writers to end. PostgreSQL calls this step *wait for lockers* (`WaitForLockers`). `CREATE INDEX` waits for each transaction that holds a lock that conflicts with `SHARE`. Every transaction that has written to the table holds such a lock. Writers that start later take their table lock after the index is in the catalog, so they maintain the index. Readers don't delay the build.

![CREATE INDEX waits for older writers before it builds the index](/images/architecture/txn/ddl-create-index-wait-for-lockers.svg)

A long-running transaction that wrote to the table therefore delays the build. Without table-level locks, the build can't see which transactions hold locks. It waits instead for every session in the database to reach the catalog version that includes the index. After `yb_wait_for_backends_catalog_version_timeout` (15 minutes by default), it fails with `timed out waiting for postgres backends to catch up`.

The build isn't online in the following cases:

- In a transaction block, `CREATE INDEX` runs as `CREATE INDEX NONCONCURRENTLY`. It prints the notice `making create index for table "..." nonconcurrent`.
- `CREATE INDEX NONCONCURRENTLY` holds a `SHARE` lock for the whole build. This lock blocks writes to the table.
- On a partitioned table, `CREATE INDEX` builds the index nonconcurrently, without a notice.

To build an index online in these cases, see [Online schema changes](#online-schema-changes).

{{<lead link="../../../troubleshoot/ysql-ddl-correctness-and-concurrency/#create-index-is-slow-or-fails">}}
To troubleshoot a slow or failed index build, see [CREATE INDEX is slow or fails](../../../troubleshoot/ysql-ddl-correctness-and-concurrency/#create-index-is-slow-or-fails).
{{</lead>}}

## Concurrent DDL

DDLs in different databases run at the same time. Each database has its own catalog version, and a DDL increments only the version of its own database. See [DDL concurrency flags](../../../reference/configuration/yb-tserver/#ddl-concurrency-flags).

Without table-level locks, DDLs in the same database can't run at the same time. Each DDL runs in its own transaction at snapshot isolation, which reads at the time the transaction starts. Each DDL that increments the catalog version updates the same row of `pg_yb_catalog_version`. When two such transactions overlap, the second write to that row conflicts with the first, and one of the DDLs fails. This conflict is the only thing that stops two DDLs from changing related catalog entries at the same time.

{{<tags/feature/ga>}} With table-level locks, the YB-TServer flag `ysql_enable_concurrent_ddl` controls DDLs in the same database. When it is true, table locks order DDLs on related objects, and DDLs on unrelated objects run at the same time. When it is false, DDLs that increment the catalog version run one at a time, even on unrelated objects. Each one takes an `EXCLUSIVE` lock on its database, and holds it until its transaction ends. Set the same value on every YB-TServer: a DDL on a node where the flag is true doesn't wait for this lock. The flag has no effect without table-level locks.

## Catalog cache consistency: invalidation messages and catalog snapshots

Every session caches the catalog. Table locks alone don't keep that cache correct. A statement can hold the right lock and still use a cached definition that is out of date. With table-level locks, two mechanisms keep the cache consistent with the catalog, as in PostgreSQL:

- **Purge stale entries with invalidation messages.** Each DDL commit records which catalog entries it changed, as invalidation messages. YB-Master sends these messages to every YB-TServer together with the release of the DDL's table locks. Each YB-TServer has the messages before any statement on it can take the released locks. A statement that then takes a table lock first applies the messages, so its cache isn't stale. A statement that takes no table lock applies them only where PostgreSQL processes invalidation messages for another reason, such as at the start of a transaction. Until then, its cache can be stale. If a session has missed too many DDLs, or its node doesn't have their messages, it refreshes its whole cache instead.
- **Refresh the catalog snapshot.** When the cache has no entry for an object, the session reads the entry from the catalog tables. It reads at a catalog snapshot, which it takes after it applies the invalidation messages. Entries that the messages didn't invalidate weren't changed by those DDLs, so they are still current. The new entry is current too, so the whole cache matches one catalog version. The read also runs inside the transaction, so the entry includes the transaction's own DDL that isn't committed yet.

![Invalidation messages and the catalog snapshot keep the cache consistent](/images/architecture/txn/ddl-catalog-cache-consistency.svg)

These mechanisms depend on table-level locks. A conflicting DDL can't commit while the statement holds its lock, so the cache stays correct until the statement ends. In turn, table-level locks require invalidation messages: with table-level locks enabled, a YB-TServer rejects the flag `ysql_yb_enable_invalidation_messages` set to false.

### Legacy mode

Legacy mode is how YSQL works without table-level locks. When a DDL commits, it increments the catalog version in `pg_yb_catalog_version`.

Every node caches the catalog. Every read or write that a node sends to a tablet carries the catalog version that it used. A tablet rejects a request in two cases:

- The request's catalog version is older than the latest breaking change.
- The request's table schema version is out of date.

A breaking change is a DDL that a running transaction must not miss. YSQL decides for each DDL whether it is one. DDLs that only create an object, such as `CREATE TABLE` or `CREATE TRIGGER`, usually aren't.

A DML statement and a DDL don't wait for each other. Instead, the version checks protect running transactions, and they are incomplete:

- A breaking change aborts the running transactions in its database. Their next request to any table fails the check, with a `40001` error.
- A change to the DocDB schema of a table, such as `ALTER TABLE ... ADD COLUMN`, aborts the running transactions that use that table. YB-Master sends the new schema to each tablet of the table. The tablet pauses writes, and aborts every active transaction that it knows about, except the DDL's own transaction. A tablet knows about a transaction after the transaction writes to it. A transaction that only read the table isn't aborted. Instead, its next request to the table fails the schema version check, with `schema version mismatch for table ...` and a `40001` error. Each request carries the schema version of the table that the session cached, and the tablet compares it with its own. Outside a transaction block, YSQL retries the statement with the new schema. Inside one, the error ends the transaction.
- A statement that needs an object that isn't in the session's cache yet reads it from the catalog. Each statement reads the catalog at a new time, so it sees DDL that other sessions committed since the transaction started.
- Other changes reach a running transaction only when it ends.

In the last case, a transaction block keeps using the cached definitions of the objects that it already used. This stale cache can make statements behave wrongly without an error. For example, a block reads a table. Another session then runs `CREATE TRIGGER` on that table. An `INSERT` into the table, later in the same block, doesn't fire the trigger.

![In legacy mode, a running block doesn't see a new trigger](/images/architecture/txn/ddl-legacy-mode-stale-cache.svg)

Two DDLs in the same database also can't run at the same time. See [Concurrent DDL](#concurrent-ddl).

{{<lead link="../../../troubleshoot/ysql-ddl-correctness-and-concurrency/#catalog-cache-consistency">}}
To troubleshoot errors and stale catalogs in legacy mode, see [Catalog cache consistency](../../../troubleshoot/ysql-ddl-correctness-and-concurrency/#catalog-cache-consistency).
{{</lead>}}

### Legacy mode compared with table-level locks

The following table compares the two modes:

| | Legacy mode | With table-level locks |
| :- | :- | :- |
| When a session picks up DDL that other sessions committed | Between transactions, for objects in the session's cache. A transaction block keeps their cached definitions until it ends. An object that isn't cached yet is read at the latest catalog, even inside a block. | Each time a statement takes a table lock. This includes statements inside a transaction block. |
| What stops a session from using an out-of-date catalog | The tablets' version checks. A breaking change aborts running transactions in its database, and a DocDB schema change aborts running transactions that use the table. Other changes aren't caught. | The table lock. A conflicting DDL either commits before the lock is granted, or waits for it. Tablets skip the catalog version check, so lock waits replace errors such as `The catalog snapshot used for this transaction has been invalidated`. They still check the table schema version, which protects the DocDB schema. |
| Catalog reads in a transaction that ran DDL | Not applicable. Each DDL commits in its own transaction. | They run in the transaction, so they see its uncommitted DDL. This makes [transactional DDL](#ddl-in-a-transaction-block) possible. |

A transaction keeps its cache consistent in this way when it takes table locks, even if it takes only the node-local locks of reads and writes. The following use legacy mode:

- Every transaction, when table-level locks are disabled.
- A session while it creates the system catalog (initdb), when the cluster is first created.
- A session while it preloads catalog tables into its cache, for example when it connects. See [YSQL catalog cache tuning](../../../best-practices-operations/ysql-catalog-cache-tuning-guide/).
- Parallel workers. A worker can't see DDL that its transaction hasn't committed, so a query that runs after a DDL in the same transaction block runs without parallel workers. See [#36825](https://github.com/yugabyte/yugabyte-db/issues/36825).

## Online schema changes

A DDL that takes an `ACCESS EXCLUSIVE` lock first waits for every running statement on the table to finish. Every statement that arrives after the DDL waits behind it, on every node, until the DDL commits. For a DDL that scans or rewrites a large table, that is the whole scan or rewrite. Where an online form exists, use it.

Online DDLs commit in several phases, each in its own transaction, so they can't run in a [transaction block](#ddl-in-a-transaction-block). In a block, `CREATE INDEX CONCURRENTLY` and `DETACH PARTITION ... CONCURRENTLY` fail, and a plain `CREATE INDEX` runs nonconcurrently.

YSQL follows PostgreSQL, so the same online alternatives apply. The examples use the following tables:

```sql
CREATE TABLE customers (id int PRIMARY KEY, name text);
CREATE TABLE orders (
  id int,
  customer_id int,
  qty int,
  total numeric,
  created_at date,
  PRIMARY KEY (id, created_at)
) PARTITION BY RANGE (created_at);
CREATE TABLE orders_2025 PARTITION OF orders FOR VALUES FROM ('2025-01-01') TO ('2026-01-01');
CREATE TABLE orders_2026 PARTITION OF orders FOR VALUES FROM ('2026-01-01') TO ('2027-01-01');
```

### Create an index

Use `CREATE INDEX CONCURRENTLY`, outside a transaction block. In a transaction block it fails, so a mistake can't turn it into a build that blocks writes.

```sql
CREATE INDEX CONCURRENTLY customers_name_idx ON customers (name);
```

### Create an index on a partitioned table

`CREATE INDEX` on a partitioned table isn't online. Instead, create the index on the parent only, build an index on each partition online, and then attach each partition's index. The parent's index becomes valid when every partition has one attached.

```sql
-- Index on the parent only. It isn't online: it takes a SHARE lock on the parent,
-- which blocks writes. It builds no index data, so it holds the lock only briefly.
CREATE INDEX orders_customer_idx ON ONLY orders (customer_id);

-- Build each partition's index online.
CREATE INDEX CONCURRENTLY orders_2025_customer_idx ON orders_2025 (customer_id);
CREATE INDEX CONCURRENTLY orders_2026_customer_idx ON orders_2026 (customer_id);

-- Attach each one to the parent's index.
ALTER INDEX orders_customer_idx ATTACH PARTITION orders_2025_customer_idx;
ALTER INDEX orders_customer_idx ATTACH PARTITION orders_2026_customer_idx;
```

### Add a CHECK constraint or a foreign key

Adding a `CHECK` constraint checks every existing row while it holds an `ACCESS EXCLUSIVE` lock, which blocks reads and writes. Adding a foreign key checks every row while it blocks writes on both tables. Instead, add the constraint as `NOT VALID`. This still takes the same lock, but only briefly: it applies the constraint to new writes and checks no existing rows. Then validate it. `VALIDATE CONSTRAINT` checks the existing rows under a `SHARE UPDATE EXCLUSIVE` lock, so reads and writes continue.

```sql
ALTER TABLE orders_2026 ADD CONSTRAINT total_positive CHECK (total >= 0) NOT VALID;
ALTER TABLE orders_2026 VALIDATE CONSTRAINT total_positive;

ALTER TABLE orders_2026 ADD CONSTRAINT orders_2026_customer_fk
  FOREIGN KEY (customer_id) REFERENCES customers (id) NOT VALID;
ALTER TABLE orders_2026 VALIDATE CONSTRAINT orders_2026_customer_fk;
```

### Changes that rewrite the table (coming soon)

The following changes rewrite the table, and they hold their lock for the whole rewrite:

- `ADD COLUMN` with a volatile default, such as `gen_random_uuid()`
- `ALTER COLUMN ... TYPE`, when the new type stores values differently
- `ADD PRIMARY KEY` and `DROP PRIMARY KEY`

Online forms of these changes are coming soon. They copy the table in the background and then switch to the copy ([#32169](https://github.com/yugabyte/yugabyte-db/issues/32169)). Until then, run these changes when few statements use the table.

### Add a partition

`CREATE TABLE ... PARTITION OF` blocks reads and writes on the parent. Instead, create the table on its own and then attach it. Attaching doesn't block reads and writes on the parent. The attach scans the new table to check that its rows fit the partition's range. If you load data into the table before you attach it, add a `CHECK` constraint that matches the range, so the attach skips this scan.

```sql
CREATE TABLE orders_2027 (LIKE orders INCLUDING ALL);
-- Load data into orders_2027 here, if any.
ALTER TABLE orders_2027 ADD CONSTRAINT orders_2027_range
  CHECK (created_at >= '2027-01-01' AND created_at < '2028-01-01');
ALTER TABLE orders ATTACH PARTITION orders_2027
  FOR VALUES FROM ('2027-01-01') TO ('2028-01-01');
```

If the parent has a default partition, keep it empty. The attach takes an `ACCESS EXCLUSIVE` lock on the default partition, and scans it to check that none of its rows belong to the new partition. On an empty default partition the scan is short, so the attach holds the lock only briefly.

### Detach a partition

`DETACH PARTITION` blocks reads and writes on the parent. Add `CONCURRENTLY`, which doesn't. `DETACH PARTITION ... CONCURRENTLY` fails if the parent has a default partition, so this change has no online form for such a table.

```sql
ALTER TABLE orders DETACH PARTITION orders_2025 CONCURRENTLY;
```

### Refresh a materialized view

`REFRESH MATERIALIZED VIEW` blocks reads of the view until it ends. Add `CONCURRENTLY`, which lets reads of the view continue. A concurrent refresh builds the new contents in a temporary table and compares them with the current rows. It then applies only the differences to the view, as deletes and inserts. The comparison can't handle two identical rows. A unique index on the view guarantees that there are none, so a concurrent refresh requires one. The index must be on columns of the view, with no `WHERE` clause.

```sql
CREATE MATERIALIZED VIEW customer_totals AS
  SELECT customer_id, sum(total) AS total FROM orders GROUP BY customer_id;
CREATE UNIQUE INDEX customer_totals_idx ON customer_totals (customer_id);

REFRESH MATERIALIZED VIEW CONCURRENTLY customer_totals;
```

### Short changes with no online form

The following changes don't scan or rewrite the table, so they finish quickly. They still take a lock that blocks writes, and some also block reads. Like any DDL, each one first waits for running transactions that hold a conflicting lock. New statements queue behind it while it waits.

- `CREATE TRIGGER`, and `ALTER TABLE ... ENABLE TRIGGER` or `DISABLE TRIGGER`, which block writes
- `ALTER TABLE ... RENAME`, `RENAME COLUMN`, `DROP COLUMN`, `DROP CONSTRAINT`, `ALTER COLUMN ... SET DEFAULT`, and `DROP DEFAULT`, which block reads and writes

The risk is the wait, not the change. A long-running transaction can hold up such a DDL for up to 10 minutes, the limit on a lock wait. Every statement on the table waits behind the DDL for that time. Set a short `lock_timeout`, such as a few seconds, before you run these DDLs. A DDL that can't get its lock in time then fails, the statements behind it continue, and you can retry the DDL later. See [Bound how long statements wait](../../../troubleshoot/ysql-ddl-correctness-and-concurrency/#bound-how-long-statements-wait).

## How other features interact with DDL

- **`ysql_dump`** takes an `ACCESS SHARE` lock on every table that it dumps, as `pg_dump` does. The lock keeps a DDL from changing a table's definition while the dump reads the table, so the dumped definition matches the dumped data. A DDL that takes `ACCESS EXCLUSIVE` on a dumped table waits for the dump. Use `--lock-wait-timeout` to limit the wait. With `--read-time`, `ysql_dump` reads at that time and takes no table locks.
- **Follower reads** currently take table locks, so they can block a DDL and wait behind one. They don't need these locks. They should take none, like reads at `yb_read_time` ([#40911](https://github.com/yugabyte/yugabyte-db/issues/40911)).
- **Reads at `yb_read_time`** take no table locks. They read the catalog as of that time.

## Upgrades / feature control

You can upgrade from a release where table-level locks are disabled. Until you finalize the upgrade, transactions don't take cluster-wide table locks (`SHARE UPDATE EXCLUSIVE` and stronger). The AutoFlag `ysql_yb_enable_global_object_locking_infra` enforces this. It stays false until you finalize the upgrade, after every node runs the new release. DDLs run in their own separate transactions, as without table-level locks.

Transactions that started before you finalize the upgrade keep running without cluster-wide locks after it. They still take their read and write locks on their own node. A `CREATE INDEX` that uses table-level locks therefore waits for them before it builds the index. For example:

1. Before you finalize the upgrade, a transaction updates a row of table `t` and doesn't commit yet. It takes a `ROW EXCLUSIVE` lock on `t`, on its own node only.
1. You finalize the upgrade. A new session runs `CREATE INDEX` on `t`, with cluster-wide locks.
1. Before it builds the index, `CREATE INDEX` asks every node for the transactions that hold a lock that conflicts with `SHARE`. The older transaction holds `ROW EXCLUSIVE` on its node, so `CREATE INDEX` waits for it to end.

Without the node-local lock, `CREATE INDEX` wouldn't wait. It would build the index while the update is uncommitted. The older transaction doesn't know about the index, so its update wouldn't reach the index when it commits. The index would then miss that row.

To disable table-level locks on a running cluster, use two rolling restarts:

1. Set the YB-TServer flag `disable_global_object_locks` to true on every node.
1. Set `enable_object_locking_for_table_locks`, `ysql_yb_ddl_transaction_block_enabled`, and `ysql_yb_enable_ddl_savepoint_support` to false. Table-level locks and transactional DDL require each other. DDL savepoints require transactional DDL. A YB-TServer therefore doesn't start if only some of these flags are false.

To enable table-level locks, do the steps in the opposite order.

{{< warning title="Contact support before you change these flags" >}}
Don't disable or enable table-level locks without [contacting YugabyteDB Support](https://support.yugabyte.com/hc/en-us/requests/new). Don't disable them in one step. If you set `enable_object_locking_for_table_locks` to false directly, some nodes take no table locks during the rolling restart, and others still do. A `CREATE INDEX` on a node with table-level locks waits only for transactions that hold conflicting locks. It doesn't wait for a transaction on a node without them. If such a transaction writes to the table while the index is built, its rows can be missing from the index. After the first step, no node takes cluster-wide locks, so every `CREATE INDEX` instead waits for every session to reach its catalog version.
{{< /warning >}}
