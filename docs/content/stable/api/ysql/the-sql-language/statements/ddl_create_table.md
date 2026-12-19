---
title: CREATE TABLE [YSQL]
headerTitle: CREATE TABLE
linkTitle: CREATE TABLE
description: Use the CREATE TABLE statement to create a table in a database.
menu:
  stable_api:
    identifier: ddl_create_table
    parent: statements
type: docs
---

## Synopsis

Use the CREATE TABLE statement to create a table in a database. It defines the table name, column names and types, primary key, and table properties.

## Syntax

{{%ebnf%}}
  create_table,
  table_elem,
  column_constraint,
  table_constraint,
  key_columns,
  hash_columns,
  partition_key,
  range_columns,
  storage_parameters,
  storage_parameter,
  index_parameters,
  references_clause,
  split_row,
  sequence_options
{{%/ebnf%}}

## Semantics

Create a table with *table_name*. If `qualified_name` already exists in the specified database, an error will be raised unless the IF NOT EXISTS clause is used.

### Primary key

Primary key can be defined in either `column_constraint` or `table_constraint`, but not in both.

There are two types of primary key columns:

- `Hash primary key columns`: The primary key may have zero or more leading hash-partitioned columns.
By default, only the first column is treated as the hash-partition column. But this behavior can be modified by explicit use of the HASH annotation.

- `Range primary key columns`: A table can have zero or more range primary key columns and it controls the top-level ordering of rows in a table (if there are no hash partition columns) or the ordering of rows among rows that share a common set of hash partitioned column values. By default, the range primary key columns are stored in ascending order. But this behavior can be controlled by explicit use of `ASC` or `DESC`.

For example, if the primary key specification is `PRIMARY KEY ((a, b) HASH, c DESC)`, then columns `a` & `b` are used together to hash partition the table, and rows that share the same values for `a` and `b` are stored in descending order of their value for `c`.

If the primary key specification is `PRIMARY KEY(a, b)`, then column `a` is used to hash partition the table, and rows that share the same value for `a` are stored in ascending order of their value for `b`.

If the leading range column increases with each insert, such as a creation timestamp or a sequence, every insert goes to the tablet that holds the newest values. To spread those inserts and still read rows in order, lead the primary key with a bucket column: a [stored generated column](#stored-generated-columns) computed as `yb_hash_code(<columns>) % <buckets>`, declared as `int`. Compute the bucket only from columns that are also in the primary key, so that uniqueness still applies to the key columns. For an example, see [Table with a bucket column in the primary key](#table-with-a-bucket-column-in-the-primary-key). For more information, see [Bucket-based indexes](../../../../../develop/data-modeling/bucket-based-index-ysql/).

{{<note title="Tables always have a primary key">}}

PostgreSQL's table storage is heap-oriented—so a table with no primary key is viable. However YugabyteDB's table storage is index-oriented (see [DocDB Persistence](../../../../../architecture/docdb)), so a table isn't viable without a primary key.

Therefore, if you don't specify a primary key at table-creation time, YugabyteDB will use the internal `ybrowid` column as PRIMARY KEY and the table will be sharded on `ybrowid HASH`.

{{</note>}}

### Foreign key

FOREIGN KEY and REFERENCES specifies that the set of columns can only contain values that are present in the referenced column(s) of the referenced table. It is used to enforce referential integrity of data.

#### Foreign keys on partitioned tables

A foreign key can reference a partitioned table, and a partitioned table can declare a foreign key.

A foreign key can reference a partitioned table only through a primary key or UNIQUE constraint that includes every column of that table's partition key. The foreign key has to list those columns as well.

For an example of how to create and manage partitioned tables in YSQL, see [Table partitioning](/stable/explore/ysql-language-features/advanced-features/partitions/).

### Unique

This enforces that the set of columns specified in the UNIQUE constraint are unique in the table, that is, no two rows can have the same values for the set of columns specified in the UNIQUE constraint.

### Check

This is used to enforce that data in the specified table meets the requirements specified in the CHECK clause.

### Default

This clause is used to specify a default value for the column. If an INSERT statement does not specify a value for the column, then the default value is used. If no default is specified for a column, then the default is NULL.

An identity column will automatically receive a new value produced by its linked sequence.

### Deferrable constraints

Constraints can be deferred using the DEFERRABLE clause. Currently, only foreign key constraints
can be deferred in YugabyteDB. A constraint that is not deferrable will be checked after every row
in a statement. In the case of deferrable constraints, the checking of the constraint can be postponed
until the end of the transaction.

Constraints marked as INITIALLY IMMEDIATE will be checked after every row in a statement.

Constraints marked as INITIALLY DEFERRED will be checked at the end of the transaction.

### IDENTITY columns

Create the column as an identity column.

An implicit sequence will be created, attached to it, and new rows will automatically have values assigned from the sequence. IDENTITY columns are implicitly NOT NULL.

ALWAYS and BY DEFAULT will determine how user-provided values are handled in INSERT and UPDATE statements.

On an INSERT statement:

- when ALWAYS is used, a user-provided value is only accepted if the INSERT statement uses OVERRIDING SYSTEM VALUE.
- when BY DEFAULT is used, then the user-provided value takes precedence. See [INSERT statement](../dml_insert/) for reference. (In the COPY statement, user-supplied values are always used regardless of this setting.)

On an UPDATE statement:

- when ALWAYS is used, a column update to a value other than DEFAULT will be rejected.
- when BY DEFAULT is used, the column can be updated normally. (OVERRIDING clause cannot be used for the UPDATE statement)

The `sequence_options` optional clause can be used to override the options of the generated sequence.

See [CREATE SEQUENCE](../ddl_create_sequence) for reference.

#### Multiple Identity Columns

PostgreSQL and YugabyteDB allow a table to have more than one identity column. The SQL standard specifies that a table can have at most one identity column.

This relaxation primarily aims to provide increased flexibility for carrying out schema modifications or migrations.

Note that the [INSERT](../dml_insert/) command can only accommodate one override clause for an entire statement. As a result, having several identity columns, each exhibiting distinct behaviours, is not effectively supported.

### Stored generated columns

A stored generated column is computed when it is written (inserted or updated) and occupies storage as if it were a normal column. A generated column cannot be written to directly. In INSERT or UPDATE commands, a value cannot be specified for a generated column, but the keyword DEFAULT may be specified. This feature is particularly useful for scenarios requiring precomputed values for indexing, sorting, or filtering, as it reduces computation overhead during queries. For example, a stored generated column can hold the bucket in a [primary key with a bucket column](#table-with-a-bucket-column-in-the-primary-key).

Several restrictions apply to the definition of generated columns and tables involving generated columns:

- The generation expression can only use immutable functions and cannot use subqueries or reference anything other than the current row in any way.
- A generation expression cannot reference another generated column.
- A generation expression cannot reference a system column, except tableoid.
- A generated column cannot have a column default or an identity definition.
- A generated column cannot be part of a partition key.

Further, for partitioned tables:

- A generated column cannot be part of a partition key.
- If a parent column is a generated column, a child column must also be a generated column using the same expression.
- If a parent column is not a generated column, a child column may be defined to be a generated column or not.

The following additional considerations apply to the use of generated columns:

- Generated columns maintain access privileges separately from their underlying base columns. So, it is possible to arrange it so that a particular role can read from a generated column but not from the underlying base columns.

- Generated columns are, conceptually, updated after BEFORE triggers have run. Therefore, changes made to base columns in a BEFORE trigger will be reflected in generated columns. But conversely, it is not allowed to access generated columns in BEFORE triggers.

- Generated columns are skipped for logical replication and cannot be specified in a CREATE PUBLICATION column list.

### TEMPORARY or TEMP

Using this qualifier will create a temporary table. Temporary tables are visible only in the current client session or transaction in which they are created and are automatically dropped at the end of the session or transaction. Any indexes created on temporary tables are temporary as well. See the section [Creating and using temporary schema-objects](../../creating-and-using-temporary-schema-objects/).

### UNLOGGED

Currently the *UNLOGGED* option is ignored. It's handled as *LOGGED* default persistence.

### TABLESPACE

Specify the name of the [tablespace](../ddl_create_tablespace/) that describes the placement configuration for this table. By default, tables are placed in the `pg_default` tablespace, which spreads the tablets of the table evenly across the cluster.

### SPLIT INTO

For hash-sharded tables, you can use the SPLIT INTO clause to specify the number of tablets to be created for the table. The hash range is then evenly split across those tablets.

Presplitting tablets, using SPLIT INTO, distributes write and read workloads on a production cluster. For example, if you have 3 servers, splitting the table into 30 tablets can provide write throughput on the table. For an example, see [Create a table specifying the number of tablets](#create-a-table-specifying-the-number-of-tablets).

{{< note title="Note" >}}

By default, YugabyteDB presplits a table in `ysql_num_shards_per_tserver * num_of_tserver` shards. The SPLIT INTO clause can be used to override that setting on a per-table basis.

{{< /note >}}

### SPLIT AT VALUES

For range-sharded tables, you can use the SPLIT AT VALUES clause to set split points to presplit range-sharded tables.

**Example**

```plpgsql
CREATE TABLE tbl(
  a int,
  b int,
  primary key(a asc, b desc)
) SPLIT AT VALUES((100), (200), (200, 5));
```

In the example above, there are three split points and so four tablets will be created:

- tablet 1: `a=<lowest>, b=<lowest>` to `a=100, b=<lowest>`
- tablet 2: `a=100, b=<lowest>` to `a=200, b=<lowest>`
- tablet 3: `a=200, b=<lowest>` to `a=200, b=5`
- tablet 4: `a=200, b=5` to `a=<highest>, b=<highest>`

To give each bucket of a primary key with a [bucket column](../../../../../develop/data-modeling/bucket-based-index-ysql/) its own tablet, split at the bucket values. For example, a primary key whose first column is a bucket with values 0 to 2 uses `SPLIT AT VALUES ((1), (2))`. For a complete example, see [Table with a bucket column in the primary key](#table-with-a-bucket-column-in-the-primary-key).

### COLOCATION

To create a colocated table, use the following command:

```sql
CREATE TABLE <name> (columns) WITH (COLOCATION = true);
```

In a colocated database, all tables (and their indexes) are colocated by default. To opt a specific table out of colocation, use the following command:

```sql
CREATE TABLE <name> (columns) WITH (COLOCATION = false);
```

This ensures that the table is not stored on the same tablet as the rest of the tables for this database, but instead has its own set of tablets. Use this option for large tables that need to be scaled out.

{{<note>}}
Setting `COLOCATION = true` has no effect if the database that the table is part of is not colocated, as currently colocation is supported only at the database level. See [Colocated tables](../../../../../additional-features/colocation/) for more details.
{{</note>}}

### Storage parameters

Storage parameters, [as defined by PostgreSQL](https://www.postgresql.org/docs/15/sql-createtable.html#SQL-CREATETABLE-STORAGE-PARAMETERS), are ignored and only present for compatibility with PostgreSQL.

### INHERITS

A table can inherit columns, check constraints, and not-null constraints from one or more parent tables. Primary keys, unique constraints, indexes, and foreign keys are not inherited. See [Table inheritance](../../ddl-inherit/).

### PARTITION BY

Partitioning is another term for physically dividing large tables in YugabyteDB into smaller, more manageable tables to improve performance. See [Table partitioning](../../../../../explore/ysql-language-features/advanced-features/partitions/) for more details.

## Examples

### Table with primary key

```plpgsql
yugabyte=# CREATE TABLE sample(k1 int,
                               k2 int,
                               v1 int,
                               v2 text,
                               PRIMARY KEY (k1, k2));
```

In this example, the first column `k1` will be HASH, while second column `k2` will be ASC.

```sql{.nocopy}
yugabyte=# \d sample
               Table "public.sample"
 Column |  Type   | Collation | Nullable | Default
--------+---------+-----------+----------+---------
 k1     | integer |           | not null |
 k2     | integer |           | not null |
 v1     | integer |           |          |
 v2     | text    |           |          |
Indexes:
    "sample_pkey" PRIMARY KEY, lsm (k1 HASH, k2)
```

### Table with range primary key

```plpgsql
yugabyte=# CREATE TABLE range(k1 int,
                              k2 int,
                              v1 int,
                              v2 text,
                              PRIMARY KEY (k1 ASC, k2 DESC));
```

### Table with a bucket column in the primary key

In the following table, rows are stored in `created_at` order, but inserts are spread across three tablets. The `bucket` column is computed from `created_at`, which is also in the primary key, and `SPLIT AT VALUES` gives each bucket its own tablet.

```plpgsql
yugabyte=# CREATE TABLE events (
               id bigint NOT NULL,
               created_at timestamptz NOT NULL,
               payload text,
               bucket int GENERATED ALWAYS AS (yb_hash_code(created_at) % 3) STORED,
               PRIMARY KEY (bucket ASC, created_at DESC, id ASC)
           ) SPLIT AT VALUES ((1), (2));
```

Queries don't refer to the bucket. To return the newest rows, the planner reads each bucket in `created_at` order and merges the results with a [merge scan](../../../../../architecture/query-layer/merge-scan/), with no sort:

```plpgsql
yugabyte=# EXPLAIN (COSTS OFF) SELECT * FROM events ORDER BY created_at DESC LIMIT 10;
```

```output
                        QUERY PLAN
-----------------------------------------------------------
 Limit
   ->  Index Scan using events_pkey on events
         Index Cond: (bucket = ANY ('{0,1,2}'::integer[]))
         Merge Sort Key: created_at DESC
         Merge Stream Key: bucket
         Merge Streams: 3
```

A lookup of one `created_at` value reads only the bucket that holds it, because the planner computes the bucket from the value.

Choose the number of buckets with care: changing it later requires a [table rewrite](../ddl_alter_table/#alter-table-operations-that-involve-a-table-rewrite).

### Table with check constraint

```plpgsql
yugabyte=# CREATE TABLE student_grade(student_id int,
                                      class_id int,
                                      term_id int,
                                      grade int CHECK (grade >= 0 AND grade <= 10),
                                      PRIMARY KEY (student_id, class_id, term_id));
```

### Table with default value

```plpgsql
yugabyte=# CREATE TABLE cars(id int PRIMARY KEY,
                             brand text CHECK (brand in ('X', 'Y', 'Z')),
                             model text NOT NULL,
                             color text NOT NULL DEFAULT 'WHITE' CHECK (color in ('RED', 'WHITE', 'BLUE')));
```

### Table with foreign key constraint

Define two tables with a foreign keys constraint.

```plpgsql
yugabyte=# CREATE TABLE products(id int PRIMARY KEY,
                                 descr text);
yugabyte=# CREATE TABLE orders(id int PRIMARY KEY,
                               pid int REFERENCES products(id) ON DELETE CASCADE,
                               amount int);
```

Insert some rows.

```plpgsql
yugabyte=# SET SESSION CHARACTERISTICS AS TRANSACTION ISOLATION LEVEL SERIALIZABLE;
yugabyte=# INSERT INTO products VALUES (1, 'Phone X'), (2, 'Tablet Z');
yugabyte=# INSERT INTO orders VALUES (1, 1, 3), (2, 1, 3), (3, 2, 2);

yugabyte=# SELECT o.id AS order_id, p.id as product_id, p.descr, o.amount FROM products p, orders o WHERE o.pid = p.id;
```

```sql{.nocopy}
 order_id | product_id |  descr   | amount
----------+------------+----------+--------
        1 |          1 | Phone X  |      3
        2 |          1 | Phone X  |      3
        3 |          2 | Tablet Z |      2
(3 rows)
```

Inserting a row referencing a non-existent product is not allowed.

```plpgsql
yugabyte=# INSERT INTO orders VALUES (1, 3, 3);
```

```sql{.nocopy}
ERROR:  insert or update on table "orders" violates foreign key constraint "orders_pid_fkey"
DETAIL:  Key (pid)=(3) is not present in table "products".
```

Deleting a product will cascade to all orders (as defined in the CREATE TABLE statement above).

```plpgsql
yugabyte=# DELETE from products where id = 1;
yugabyte=# SELECT o.id AS order_id, p.id as product_id, p.descr, o.amount FROM products p, orders o WHERE o.pid = p.id;
```

```sql{.nocopy}
 order_id | product_id |  descr   | amount
----------+------------+----------+--------
        3 |          2 | Tablet Z |      2
(1 row)
```

### Table with unique constraint

```plpgsql
yugabyte=# CREATE TABLE translations(message_id int UNIQUE,
                                     message_txt text);
```

### Create a table specifying the number of tablets

To specify the number of tablets for a table, you can use the CREATE TABLE statement with the [SPLIT INTO](#split-into) clause.

```plpgsql
yugabyte=# CREATE TABLE tracking (id int PRIMARY KEY) SPLIT INTO 10 TABLETS;
```

### Opt a table out of colocation

```plpgsql
yugabyte=# CREATE DATABASE company WITH COLOCATION = true;

yugabyte=# CREATE TABLE employee(id INT PRIMARY KEY, name TEXT) WITH (COLOCATION = false);
```

In this example, database `company` is colocated and all tables other than the `employee` table are stored on a single tablet.

## See also

- [ALTER TABLE](../ddl_alter_table)
- [CREATE TABLE AS](../ddl_create_table_as)
- [DROP TABLE](../ddl_drop_table)
