---
title: Advanced topics
headerTitle: Advanced topics
linkTitle: Advanced topics
description: Advanced topics for Change Data Capture in YugabyteDB.
aliases:
  - /stable/explore/change-data-capture/using-logical-replication/advanced-topic/
menu:
  stable:
    parent: explore-change-data-capture-logical-replication
    identifier: advanced-topics
    weight: 50
type: docs
---

This section explores a range of topics designed to provide deeper insights and enhance your understanding of advanced functionalities.

## Schema evolution

A change in the schema of the tables (ALTER TABLE) being streamed is transparently handled by the database without manual intervention.

This is illustrated in the following example. The client used for the example is [pg_recvlogical](../../../../explore/change-data-capture/#try-it-out).

1. Create a table and create the replication slot. pg_recvlogical uses the test_decoding output plugin by default.

    ```sql
    CREATE TABLE demo_table (id INT PRIMARY KEY);
    ```

    ```sh
    pg_recvlogical -d yugabyte --slot=demo_slot --create-slot
    ```

1. Start streaming the changes from the replication slot.

    ```sh
    pg_recvlogical -d yugabyte --slot=demo_slot --start -f -
    ```

1. In a new shell, start ysqlsh and insert some data.

    ```sh
    bin/ysqlsh
    ```

    ```sql
    INSERT INTO demo_table VALUES (1);
    INSERT INTO demo_table VALUES (2);
    ```

    pg_recvlogical receives the inserts and prints it on the console.

    ```output
    BEGIN 2
    TABLE public.demo_table: INSERT: id[integer]:1
    COMMIT 2
    BEGIN 3
    TABLE public.demo_table: INSERT: id[integer]:2
    COMMIT 3
    ```

1. Add a new column to the `demo_table` and insert some more rows.

    ```sql
    ALTER TABLE demo_table ADD COLUMN address TEXT;
    INSERT INTO demo_table VALUES (3, 'address1');
    INSERT INTO demo_table VALUES (4, 'address2');
    ```

    Without any manual intervention, pg_recvlogical receives the inserts with the new schema and prints it on the console.

    ```output
    BEGIN 4
    TABLE public.demo_table: INSERT: id[integer]:3 col_text[text]:'address1'
    COMMIT 4
    BEGIN 5
    TABLE public.demo_table: INSERT: id[integer]:4 col_text[text]:'address2'
    COMMIT 5
    ```

## Adding tables to publication

The publication's tables list can change in two ways. The first way is by adding a table to the publication by performing an `ALTER PUBLICATION`:

```sql
CREATE TABLE test_table_1(id INT PRIMARY KEY, aa INT, bb INT);
CREATE TABLE test_table_2(id INT PRIMARY KEY, aa INT, bb INT);

CREATE PUBLICATION PUB FOR TABLE test_table_1;

-- Start consumption through a replication slot.

ALTER PUBLICATION ADD TABLE test_table_2;

CREATE TABLE test_table_3(id INT PRIMARY KEY, aa INT, bb INT);

ALTER PUBLICATION ADD TABLE test_table_3;
```

The second way is when a table is added to an `ALL TABLES` publication upon creation:

```sql
CREATE TABLE test_table_1(id INT PRIMARY KEY, aa INT, bb INT);

CREATE PUBLICATION PUB FOR ALL TABLES;

-- Start consumption through a replication slot.

CREATE TABLE test_table_2(id INT PRIMARY KEY, aa INT, bb INT);
```

As the publication was created for ALL TABLES, ALTER PUBLICATION is not required.

### Implicit publication

Available in v2026.1 and later.

A slot gets its mode when the slot is created. When you upgrade to v2026.2 or later, you can convert a slot that uses periodic publication to implicit publication. For details, see [Upgrade replication slots for transactional DDL](../../../../manage/upgrade-logical-replication-transactional-ddl/). A slot that uses implicit publication, including a converted slot, can't stream if `ysql_yb_enable_implicit_dynamic_tables_logical_replication` is later set to `false`.

When implicit publication is enabled (the default), changes to a publication are reflected in the logical replication polling tables list at the correct commit time. No events from newly added tables are missed. This behavior matches PostgreSQL. (Implicit publication applies only to the logical replication model of CDC.)

Regardless of lag, a logical replication stream detects publication changes at the correct point in time and streams all events from the altered publication from that point forward.

For example:

```sql
-- Assuming a replication slot is using the publication pub
ALTER PUBLICATION pub ADD TABLE employees;
INSERT INTO employees VALUES (1342, 'John Doe'); -- This will be captured by CDC

ALTER PUBLICATION pub DROP TABLE employees;
INSERT INTO employees VALUES (1343, 'Jane Doe'); -- This will NOT be captured by CDC
```

For architectural details, see [Publication change detection](../../../../architecture/docdb-replication/cdc-logical-replication/#publication-change-detection) in the logical replication architecture documentation.

Implicit publication is controlled by the following flags. Set them on both YB-Master and YB-TServer.

| Flag | Details |
| :--- | :--- |
| [ysql_yb_enable_implicit_dynamic_tables_logical_replication](../../../../reference/configuration/yb-tserver/#ysql-yb-enable-implicit-dynamic-tables-logical-replication) | When set to `true` (default), modifications to a publication are reflected implicitly, providing PostgreSQL-like semantics for dynamic tables. When set to `false`, the publication's tables list is [periodically refreshed](#periodic-publication). |
| cdc_enable_dynamic_schema_changes | Auto flag that guards feature deployment. This flag is automatically promoted as part of the upgrade process. The feature can be used only after this flag has been promoted. |

### Periodic publication

If [ysql_yb_enable_implicit_dynamic_tables_logical_replication](../../../../reference/configuration/yb-tserver/#ysql-yb-enable-implicit-dynamic-tables-logical-replication) is set to `false`, YugabyteDB does not apply publication changes immediately. (This is also the behavior in versions earlier than v2026.1.) Instead, the publication's tables list is periodically refreshed, and changes (if any) are applied. This behavior differs from PostgreSQL.

You manage the refresh interval using the [cdcsdk_publication_list_refresh_interval_secs](../../../../reference/configuration/yb-tserver/#cdcsdk-publication-list-refresh-interval-secs) flag. This means that any changes made to the publication's tables list will be applied after `cdcsdk_publication_list_refresh_interval_secs` in the worst case. The default is 15 minutes (900 seconds).

To illustrate how this works, suppose `cdcsdk_publication_list_refresh_interval_secs` is set to 900 seconds (15 minutes) and the publication's tables list is being refreshed every 15 minutes at 8:00 am, 8:15 am, 8:30 am, and so on. A change made to the publication's tables list at 8:01 am will be applied at 8:15 am. Equally, a change made to the publication's tables list at 8:14 am will also be applied at 8:15 am.

You can change the refresh interval at run time, but the change becomes effective only after some time. For example, suppose you change `cdcsdk_publication_list_refresh_interval_secs` from 900 seconds (15 minutes) to 300 seconds (5 minutes) at 8:01 am. This change is only applied after 8:15 am. That is, the publication's tables list will next be refreshed at 8:15 am. Then the next refresh will happen at 8:20 am, and subsequent refreshes will take place every 5 minutes.

To enable dynamic table addition with minimal delay, perform the following steps:

1. Set the [cdcsdk_publication_list_refresh_interval_secs](../../../../reference/configuration/yb-tserver/#cdcsdk-publication-list-refresh-interval-secs) flag to a lower value, such as 60 or 120 seconds.

    ```sh
    ./yb-ts-cli --server_address=<tserverIpAddress:tserverPort> set_flag cdcsdk_publication_list_refresh_interval_secs 120
    ```

    The new setting only takes place after the next publication refresh is performed.

1. After you start receiving records from the newly added table in the publication, reset `cdcsdk_publication_list_refresh_interval_secs` to its original value (that is, 900 seconds).

    ```sh
    ./yb-ts-cli --server_address=<tserverIpAddress:tserverPort> set_flag cdcsdk_publication_list_refresh_interval_secs 900
    ```

{{< note title="Important" >}}
If you lower the value of `cdcsdk_publication_list_refresh_interval_secs`, you should set the value of the flag back to its original value after you start receiving changes from the new table, as every refresh incurs overhead.
{{< /note >}}

## Streaming DDLs causing table rewrite

By default (v2026.1 and later), you can perform DDL on _non-colocated_ tables in a database with active logical replication without dropping replication slots. When a DDL causes a table rewrite, logical replication detects it, sends a DDL event to the client, and transitions to streaming changes from the re-written table's tablets after finishing data from the older tablets.

For more details, see [Table rewrite and DROP TABLE handling](../../../../architecture/docdb-replication/cdc-logical-replication/#table-rewrite-and-drop-table-handling).

This feature is controlled by the following flag. Set the flag on both YB-Master and YB-TServer.

| Flag | Details |
| :--- | :--- |
| [enable_table_rewrite_for_cdcsdk_table](../../../../reference/configuration/yb-tserver/#enable-table-rewrite-for-cdcsdk-table) | When set to `true` (the default), CDC does not block DDLs that cause table rewrites. Records from the re-written tablets are streamed after CDC finishes streaming data from the older tablets. When set to `false`, any DDL that causes a table rewrite (for example, [ALTER TYPE](../../../../api/ysql/the-sql-language/statements/ddl_alter_table/#alter-type-with-table-rewrite)) is blocked when CDC is active on the database (this is also the behavior in versions earlier than v2026.1); to perform such a DDL, you have to drop replication slots, run the DDL, and recreate the slots, potentially requiring a new CDC snapshot. |

<!-- This is an auto-flag, so commenting it out
cdc_enable_dynamic_schema_changes | Auto flag that guards feature deployment. This flag is automatically promoted as part of the upgrade process. The feature can be used only after this flag has been promoted. -->

### Unsupported scenarios

- When you truncate a table that is being replicated by CDC, CDC does not send a truncate record to the client. Tracked in {{<issue 29674>}}.
- When a DDL causes a table rewrite, existing data is re-written to new tablets. CDC re-sends this existing data again after the table rewrite. Tracked in {{<issue 31636>}}.
- Streaming DDLs that cause table rewrites is not supported for _colocated_ tables when CDC is enabled. Tracked in {{<issue 31908>}}.

## Transactional DDL

Available in v2026.2 and later.

With [transactional DDL](../../../../architecture/transactions/transactional-ddl/), DDL statements run as part of the enclosing transaction block, and are committed or rolled back with it. Logical replication streams such transactions the same way PostgreSQL does, without any manual intervention:

- Each change in a transaction is streamed with the schema the table had when the change was made.
- A table created in a transaction is streamed from that transaction onward.
- A DDL that is rolled back, either with the transaction or to a [savepoint](../../../../architecture/transactions/transactional-ddl/#rollback-capabilities), is never seen by the client. Changes that are rolled back with it are not streamed, and later changes are streamed with the schema the table had before the rolled-back DDL.
- Publication changes made in a transaction take effect at the point in the transaction where they are made, and only if the transaction commits.

The publication behavior and the examples in this section apply to slots that use [implicit publication](#implicit-publication), the default.

{{< warning title="Important" >}}
Every replication slot created before v2026.2 must be prepared during the upgrade to v2026.2, whether or not you use transactional DDL. Slots that you don't prepare can become unusable, and you must drop them and re-snapshot. For the steps, see [Upgrade replication slots for transactional DDL](../../../../manage/upgrade-logical-replication-transactional-ddl/).
{{< /warning >}}

The following example illustrates schema changes in transaction blocks. The client used for the example is [pg_recvlogical](../../../../explore/change-data-capture/#try-it-out).

1. Create a table and create the replication slot. If you ran the [schema evolution](#schema-evolution) example, first drop `demo_table` and run `pg_recvlogical -d yugabyte --slot=demo_slot --drop-slot`. `pg_recvlogical` uses the `test_decoding` output plugin by default.

    ```sql
    CREATE TABLE demo_table (id INT PRIMARY KEY, name TEXT);
    ```

    ```sh
    pg_recvlogical -d yugabyte --slot=demo_slot --create-slot
    ```

1. Start streaming the changes from the replication slot.

    ```sh
    pg_recvlogical -d yugabyte --slot=demo_slot --start -f -
    ```

1. In a new shell, start ysqlsh and run a transaction that inserts a row, adds a column, inserts a row using the new column, and creates and populates a new table.

    ```sh
    bin/ysqlsh
    ```

    ```sql
    BEGIN;
    INSERT INTO demo_table VALUES (1, 'alice');
    ALTER TABLE demo_table ADD COLUMN email TEXT;
    INSERT INTO demo_table VALUES (2, 'bob', 'bob@example.com');
    CREATE TABLE demo_audit (id INT PRIMARY KEY, note TEXT);
    INSERT INTO demo_audit VALUES (1, 'added email column');
    COMMIT;
    ```

    pg_recvlogical receives the whole transaction. Each row is streamed with the columns that existed when it was written, and the rows of the new table are included.

    ```output
    BEGIN 2
    table public.demo_table: INSERT: id[integer]:1 name[text]:'alice'
    table public.demo_table: INSERT: id[integer]:2 name[text]:'bob' email[text]:'bob@example.com'
    table public.demo_audit: INSERT: id[integer]:1 note[text]:'added email column'
    COMMIT 2
    ```

1. Drop a column in a transaction, and then roll the transaction back. Then insert a row.

    ```sql
    BEGIN;
    ALTER TABLE demo_table DROP COLUMN name;
    INSERT INTO demo_table VALUES (3, 'carol@example.com');
    ROLLBACK;

    INSERT INTO demo_table VALUES (3, 'carol', 'carol@example.com');
    ```

    Nothing from the rolled-back transaction is streamed, and the next row is streamed with the `name` column.

    ```output
    BEGIN 3
    table public.demo_table: INSERT: id[integer]:3 name[text]:'carol' email[text]:'carol@example.com'
    COMMIT 3
    ```

1. In a transaction, drop a column after a savepoint and roll back to the savepoint. Then add a different column, and commit.

    ```sql
    BEGIN;
    INSERT INTO demo_table VALUES (4, 'dave', 'dave@example.com');
    SAVEPOINT before_drop;
    ALTER TABLE demo_table DROP COLUMN email;
    INSERT INTO demo_table VALUES (5, 'erin');
    ROLLBACK TO SAVEPOINT before_drop;
    ALTER TABLE demo_table ADD COLUMN phone TEXT;
    INSERT INTO demo_table VALUES (6, 'frank', 'frank@example.com', '555-0100');
    COMMIT;
    ```

    The dropped column and the row written after the savepoint are rolled back, so they are not streamed. The row written after `ADD COLUMN` is streamed with both the `email` and the `phone` columns.

    ```output
    BEGIN 4
    table public.demo_table: INSERT: id[integer]:4 name[text]:'dave' email[text]:'dave@example.com'
    table public.demo_table: INSERT: id[integer]:6 name[text]:'frank' email[text]:'frank@example.com' phone[text]:'555-0100'
    COMMIT 4
    ```

Publication changes in a transaction block work the same way. For example:

```sql
-- Assuming a replication slot is using the publication pub, which contains the table products
BEGIN;
CREATE TABLE inventory (id INT PRIMARY KEY, qty INT);
ALTER PUBLICATION pub ADD TABLE inventory;
INSERT INTO inventory VALUES (1, 10); -- This will be captured by CDC
COMMIT;

BEGIN;
ALTER PUBLICATION pub DROP TABLE products;
ROLLBACK;
INSERT INTO products VALUES (1, 'gizmo'); -- This will be captured by CDC

BEGIN;
ALTER PUBLICATION pub DROP TABLE products;
INSERT INTO products VALUES (2, 'sprocket'); -- This will NOT be captured by CDC
COMMIT;
```

### Limitations

- With a `FOR ALL TABLES` publication, if a transaction creates a table and later drops another table, changes made to the dropped table after the `CREATE TABLE` are not streamed. In the following example, the row `(2, 'after_create')` is not streamed:

    ```sql
    -- Assuming a replication slot is using a FOR ALL TABLES publication
    BEGIN;
    INSERT INTO t1 VALUES (1, 'before_create'); -- This will be captured by CDC
    CREATE TABLE t2 (a INT PRIMARY KEY, b TEXT);
    INSERT INTO t1 VALUES (2, 'after_create');  -- This will NOT be captured by CDC
    DROP TABLE t1;
    COMMIT;
    ```

    To avoid this, run `DROP TABLE` in a separate transaction from `CREATE TABLE`.

## Initial snapshot

The [initial snapshot](../../../../architecture/docdb-replication/cdc-logical-replication/#initial-snapshot) data for a table is consumed by executing a snapshot query (SELECT statement). To ensure that the streaming phase continues exactly from where the snapshot left, this snapshot query is executed as of a specific database state. In YugabyteDB, this database state is represented by a value of `HybridTime`. Changes due to transactions with commit time strictly greater than this snapshot `HybridTime` will be consumed during the streaming phase.

The consistent database state on which the snapshot query is to be executed is specified using the following commands:

```sql
SET yb_disable_catalog_version_check = true;
BEGIN;
SET LOCAL yb_read_time TO '<consistent_point commit time> ht';
```

The SELECT statement corresponding to the snapshot query should then be executed as part of the same transaction. `yb_disable_catalog_version_check` must be set first, because `yb_read_time` can't otherwise be set inside a transaction block.

The HybridTime value to use is the `yb_restart_commit_ht` of the slot, which you can obtain by executing the following query:

```sql
select yb_restart_commit_ht
from pg_replication_slots where slot_name = <slot_name>;
```

For more information on the `pg_replication_slots` catalog view, refer to [pg_replication_slots](../monitor/#pg-replication-slots).

The `snapshot_name` field returned by the [CREATE_REPLICATION_SLOT](../../../../api/ysql/the-sql-language/statements/streaming_create_repl_slot/) command contains this HybridTime only when the slot is created with `USE_SNAPSHOT`. With the default `EXPORT_SNAPSHOT` (v2025.2.2 and later), it contains an exported snapshot name instead, to be used with `SET TRANSACTION SNAPSHOT` in a `REPEATABLE READ` transaction on another connection, in place of the commands above. See [Initial snapshot](../key-concepts/#initial-snapshot) in Key concepts.

### Using the HYBRID_TIME LSN

YugabyteDB currently supports two types of [LSN](../key-concepts/#lsn-type), SEQUENCE and HYBRID_TIME. In HYBRID_TIME mode, you can specify a hybrid time value `t` in the `pg_lsn` format and the replication stream will begin streaming transactions committed after `t`.

To obtain the current hybrid time value, use the `yb_get_current_hybrid_time_lsn()` function:

```sql
SELECT * FROM yb_get_current_hybrid_time_lsn();
```

This gives an output in terms of a long value. You can further convert this to `pg_lsn` format by defining the following method:

```sql
CREATE OR REPLACE FUNCTION get_current_lsn_format()
RETURNS text AS $$
DECLARE
    ht_lsn bigint;
    formatted_lsn text;
BEGIN
    SELECT yb_get_current_hybrid_time_lsn() INTO ht_lsn;
    SELECT UPPER(format('%s/%s', to_hex(ht_lsn >> 32), to_hex(ht_lsn & 4294967295)))
    INTO formatted_lsn;
    RETURN formatted_lsn;
END;
$$ LANGUAGE plpgsql;
```

Using the value from the method `get_current_lsn_format()`, you can now start your replication stream using:

```sh
START_REPLICATION SLOT rs LOGICAL 62D63025/5462E000;
```

{{< note title="Important" >}}

The replication slot being used must be created with LSN type `HYBRID_TIME`.

The `yb_get_current_hybrid_time_lsn()` function only works with LSN type `HYBRID_TIME`, and will not work with `SEQUENCE`.

{{< /note >}}

### Permissions

Only a superuser can execute the command to set the value of `yb_read_time`.

For a non-superuser to be able to perform an initial snapshot, perform the following additional setup as a superuser (in addition to granting the required SELECT and USAGE privileges):

```sql
CREATE ROLE appuser WITH LOGIN REPLICATION;
CREATE SCHEMA appuser AUTHORIZATION appuser;

CREATE OR REPLACE PROCEDURE appuser.set_yb_read_time(value TEXT)
LANGUAGE plpgsql
AS $$
BEGIN
  EXECUTE 'SET LOCAL yb_read_time = ' || quote_literal(value);
END;
$$
SECURITY DEFINER;

CREATE OR REPLACE PROCEDURE appuser.disable_catalog_version_check()
LANGUAGE plpgsql
AS $$
BEGIN
    EXECUTE 'SET yb_disable_catalog_version_check = true';
END;
$$
SECURITY DEFINER;

REVOKE EXECUTE ON PROCEDURE appuser.disable_catalog_version_check FROM PUBLIC;
GRANT EXECUTE ON PROCEDURE appuser.disable_catalog_version_check TO appuser;
```

With this setup, the command to be executed by the application user as part of the transaction prior to executing the snapshot SELECT query would be:

```sql
CALL disable_catalog_version_check();
CALL set_yb_read_time('<consistent_point commit time> ht');
```

## Replication origins

{{<tags/feature/ea idea="2525">}}Replication origins provide a mechanism to track the origin of changes in logical replication, which is essential for implementing bi-directional replication setups and preventing replication loops.

Replication origins are intended to make it easier to implement logical replication solutions on top of logical decoding. Using a replication origin, you can change replication behavior based on the origin of a row. This is particularly useful for preventing loops in bi-directional replication setups, where changes replicated from a remote node should not be replicated back to that same node.

In a bi-directional replication setup where two databases replicate changes to each other, replication origins help prevent infinite loops as follows:

1. When changes are applied on Database A that originated from Database B, those changes are tagged with Database B's replication origin.

1. When Database A streams changes to Database B, the output plugin can filter out changes that have Database B's replication origin, preventing those changes from being sent back to Database B.

This ensures that changes only flow in one direction.

The YugabyteDB implementation of replication origins mimics that of PostgreSQL; refer to [Replication Progress Tracking](https://www.postgresql.org/docs/15/replication-origins.html) in the PostgreSQL documentation.

### Properties

Replication origins have two properties:

| Property | Description |
| :--- | :--- |
| Name | Free-form text identifier that should be used to refer to the origin across systems. It should be used in a way that makes conflicts between replication origins created by different replication solutions unlikely (for example, by prefixing the replication solution's name to it). |
| ID | Internal identifier used to avoid having to store the long name in situations where space efficiency is important. The ID should never be shared across systems. |

### Create and manage replication origins

Create, drop, and query replication origins using the following functions:

- Create a replication origin:

    ```sql
    SELECT pg_replication_origin_create('origin_name');
    ```

    This function creates a new replication origin with the specified name and returns the assigned origin ID.

- Drop a replication origin:

    ```sql
    SELECT pg_replication_origin_drop('origin_name');
    ```

- View replication origins:

    Replication origins can be viewed in the `pg_replication_origin` [system catalog](../../../../architecture/system-catalog/):

    ```sql
    SELECT * FROM pg_replication_origin;
    ```

### Setting up replication origin for a session

To mark a session as replaying from a remote node, use the `pg_replication_origin_session_setup()` function:

```sql
SELECT pg_replication_origin_session_setup('origin_name');
```

When a replication origin is set up for a session, every change and transaction passed to output plugin callbacks generated by that session is tagged with the replication origin of the generating session. This allows output plugins to treat changes differently based on their origin, for example, by ignoring all but locally-originating rows.

To reset the replication origin for a session, use the following function:

```sql
SELECT pg_replication_origin_session_reset();
```

### How it works with the logical replication protocol

The PostgreSQL logical replication protocol streams transactions with origin information by including an optional meta message for each transaction if it has an origin set. This allows clients consuming the replication stream to:

- Identify the origin of each transaction
- Filter out transactions that originated from a specific remote node to prevent replication loops
- Implement different processing logic based on the transaction origin

When a session has a replication origin configured using `pg_replication_origin_session_setup()`, the origin information is included in the WAL records and streamed as part of the logical replication protocol. This enables output plugins and replication clients to detect the origin of events and avoid loops in bi-directional replication setups.
