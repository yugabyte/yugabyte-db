---
title: Faster writes to new tables
headerTitle: Faster writes to new tables
linkTitle: Faster writes to new tables
description: Speed up writes into tables that the same transaction created or rebuilt.
headcontent: Skip the provisional-write step when loading a table the same transaction created
tags:
  other: ysql
menu:
  stable:
    identifier: new-table-writes
    parent: explore-transactions
    weight: 310
type: docs
---

YugabyteDB speeds up statements that load data into a table the same transaction just created or rebuilt. The optimization is enabled by default, both for statements run on their own and inside explicit transaction blocks, and requires no application change.

{{<lead link="../../../architecture/transactions/skip-intents/">}}
For write-path details, concurrent-reader behavior, and compatibility, see [Skip intents optimization](../../../architecture/transactions/skip-intents/).
{{</lead>}}

## How it works

YugabyteDB normally writes rows into a provisional store first ([intents](../../../architecture/transactions/distributed-txns/#provisional-records)) and moves them into the main store when the transaction commits. That extra step exists so other sessions never see uncommitted rows.

When a statement writes into a table that the same transaction created, no other session can see that table until the transaction commits. YugabyteDB detects this and writes straight to the main store, which removes roughly half the write work and all of the commit-time cleanup for bulk operations.

Results and durability are unchanged, and the writing transaction sees its own data exactly as it would otherwise.

## Try it

{{% explore-setup-single-new %}}

`CREATE TABLE AS` creates the table and loads it in the same statement, so the optimization applies by default:

```plpgsql
CREATE TABLE sample AS
  SELECT generate_series(1, 100000) AS id;
```

To turn the optimization off for a session (for example, if other sessions may query the table during the load):

```plpgsql
SET yb_enable_new_relation_fastpath_write = off;
```

## Which operations are faster

The optimization applies to writes into a relation that the current transaction created or rebuilt, including:

- [CREATE TABLE AS](../../../api/ysql/the-sql-language/statements/ddl_create_table_as/) and `SELECT INTO`
- [COPY](../../../api/ysql/the-sql-language/statements/cmd_copy/) or [INSERT](../../../api/ysql/the-sql-language/statements/dml_insert/) into a table created earlier in the same transaction
- [ALTER TABLE](../../../api/ysql/the-sql-language/statements/ddl_alter_table/#alter-table-operations-that-involve-a-table-rewrite) operations that rebuild the table, including adding or dropping a PRIMARY KEY, changing a column's data type, and adding a column with a volatile default
- [REFRESH MATERIALIZED VIEW](../../../api/ysql/the-sql-language/statements/ddl_refresh_matview/) without `CONCURRENTLY`
- [CREATE INDEX](../../../api/ysql/the-sql-language/statements/ddl_create_index/) on a table created in the same transaction

Adding or dropping a primary key rebuilds the whole table in YugabyteDB, because rows are physically stored in primary-key order. These statements benefit more in YugabyteDB than the same statements would in PostgreSQL, where `ADD PRIMARY KEY` only builds an index.

## Use it inside transaction blocks

The optimization also applies inside explicit transaction blocks (`BEGIN` … `COMMIT`), so you can create a table and load it in separate statements:

```plpgsql
BEGIN;
CREATE TABLE staging (id int PRIMARY KEY, payload text);
COPY staging FROM '/data/load.csv' WITH (FORMAT csv);
COMMIT;
```

It also covers statements inside `DO` blocks, inside procedures called with `CALL`, and inside trigger bodies.

Inside a transaction block, the optimization requires [transactional DDL](../../../architecture/transactions/transactional-ddl/), and applies under Read Committed and Repeatable Read isolation. For details, see [Transaction blocks](../../../architecture/transactions/skip-intents/#transaction-blocks).

## Pre-split large target tables

YugabyteDB does not automatically split a table until the transaction that created it commits. A `CREATE TABLE AS` or materialized view therefore loads all its rows into the table's initial tablets. For loads of a terabyte or more, this can make the load noticeably slower than loading into a table that already has enough tablets.

For very large loads, create a hash-sharded table with enough tablets up front using [SPLIT INTO](../../../api/ysql/the-sql-language/statements/ddl_create_table/#split-into), and load it in the same transaction block:

```plpgsql
BEGIN;
CREATE TABLE orders_copy (
  id bigint,
  customer_id int,
  total numeric,
  PRIMARY KEY (id HASH)
) SPLIT INTO 48 TABLETS;
INSERT INTO orders_copy SELECT id, customer_id, total FROM orders;
COMMIT;
```

Because the table is created and loaded in the same transaction, the `INSERT` still gets the optimization, and the load is spread across all the tablets from the start.

The YB-Master flag [enable_tablet_split_of_uncommitted_ysql_tables](../../../reference/configuration/yb-master/#enable-tablet-split-of-uncommitted-ysql-tables) controls whether tables can be split before the transaction that created them commits.

## Limitations

The following are not sped up. Statements still succeed; they use the normal write path.

- The table was not created or rebuilt in the current transaction.
- [Colocated](../../../additional-features/colocation/) tables and temporary tables.
- After a [SAVEPOINT](../../ysql-language-features/advanced-features/savepoints/), or inside a PL/pgSQL block with an `EXCEPTION` clause.
- Databases that have a publication or a CDC stream.
- `REFRESH MATERIALIZED VIEW CONCURRENTLY`.
- Statements inside a transaction block under Serializable isolation. Statements run on their own still benefit at every isolation level.

If concurrent sessions may query the table while it is being loaded, turn the optimization off for that work, or see [Concurrent readers](../../../architecture/transactions/skip-intents/#concurrent-readers).

For session settings and flags, see [yb_enable_new_relation_fastpath_write](../../../reference/configuration/yb-tserver/#yb-enable-new-relation-fastpath-write).
