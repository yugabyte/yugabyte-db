---
title: Packed rows in DocDB
headerTitle: Packed rows in DocDB
linkTitle: Packed rows
description: Packed rows implementation in DocDB
headcontent: Understand how packed rows are implemented in DocDB
menu:
  stable:
    identifier: docdb-packed-rows
    parent: docdb
    weight: 200
type: docs
---

Originally DocDB used to store individual column data of a row as multiple key-value pairs. Although this has advantages when single columns are looked up, it also meant multiple lookups for multiple columns and also led to increase in storage space. To overcome this, DocDB uses Packed rows, which means that an entire row is stored as a single key-value pair.

The packed row format for the YSQL API is {{<tags/feature/ga>}} as of v2.20.0, and for the YCQL API is {{<tags/feature/tp>}}.

In v2026.2 and later, YSQL tables use [packed row V2](#packed-row-formats) by default, a more compact encoding that reduces the storage needed for each row.

## Overview

A row corresponding to the user table is stored as multiple key-value pairs in DocDB. For example, a row with one primary key `K` and `n` non-key columns, that is, `K (primary key)  |  C1 (column)  | C2  | ………  | Cn`, would be stored as `n` key-value pairs - `<K, C1> <K, C2> .... <K, Cn>`.

With packed row format, it would be stored as a single key-value pair: `<K, packed {C1, C2...Cn}>`.

While user-defined types (UDTs) can be used to achieve the packed row format at the application level, native support for packed row format has the following benefits:

* Lower storage footprint.
* Efficient INSERTs, especially when a table has large number of columns.
* Faster multi-column reads, as the reads need to fetch fewer key value pairs.
* UDTs require application rewrite, and therefore not necessarily an option for all use cases, like latency sensitive update workloads.

## Enable packed row

Packed row for YSQL is enabled by default for new universes in v2.20.0 and later.

If you upgrade a universe that does not have packed row enabled to a version earlier than v2025.1, packed row for YSQL _is not_ automatically enabled.

If you upgrade a universe that does not have packed row enabled to v2025.1 or later, packed row for YSQL is automatically enabled.

Packed row V2 for YSQL is enabled by default for new universes in v2026.2 and later. When you upgrade an existing universe to v2026.2 or later, packed row V2 is enabled after you [finalize the upgrade](../../../manage/upgrade-deployment/#a-finalize-phase). Until then, YSQL rows continue to be written in the V1 format.

You can configure packed row format using the [Packed row flags](../../../reference/configuration/yb-tserver/#packed-row-flags).

## Design

Following are the design aspects of packed row format:

* **Inserts**: Entire row is stored as a single key-value pair.

* **Updates**:  If some column(s) are updated, then each such column update is stored as a key-value pair in DocDB (same as without packed rows). For YSQL, if all non-key columns are updated and the [ysql_enable_pack_full_row_update](../../../reference/configuration/yb-tserver/#ysql-enable-pack-full-row-update) flag is set to true (default is false), then the row is stored in the packed format as one single key-value pair. To have CDC report these rows as UPDATE events, also set [ysql_mark_update_packed_row](../../../reference/configuration/yb-tserver/#ysql-mark-update-packed-row) to true. This scheme adopts both efficient updates and efficient storage.

* **Select**: Scans need to construct the row from packed inserts as well as non-packed update(s), if any.

* **Point lookups**: Point lookups will be just as fast as without packed row as fundamentally, we will still be seeking a single key-value pair from DocDB.

* **Compactions**: Compactions produce a compact version of the row, if the row has unpacked fragments due to updates. When compaction rewrites a packed row, it uses the latest schema version and the packed row format that is currently configured.

* **Backward compatibility**: Read code can interpret non-packed format as well. Writes/updates can produce non-packed format as well. Once a row is packed, it cannot be unpacked.

## Packed row formats

DocDB supports two encodings for packed rows. Both formats start with a value type byte that identifies the format, followed by the schema version of the row. The schema version identifies the column layout used to decode the row, which is how existing rows remain readable after schema changes such as `ALTER TABLE ... ADD COLUMN`.

| Format | Used by | Column encoding | NULL values |
| :----- | :------ | :-------------- | :---------- |
| V1 | YSQL (v2026.1 and earlier, or when V2 is disabled) and YCQL | A 4-byte offset for each column, followed by each column value in the standard DocDB value encoding, including a value type byte. | Each NULL column still uses a 4-byte offset. |
| V2 | YSQL (default in v2026.2 and later) | Values are stored back to back based on the column data type. Fixed-size types (such as integers) are stored without a prefix, and variable-length types (such as text) have a 1-byte or 4-byte length prefix. | Tracked in a null bitmap that uses one bit per column. The bitmap is omitted when no column is NULL. |

The V2 format is modeled on how PostgreSQL stores rows on disk: a null bitmap in the header, followed by column data laid out by data type. Because V2 drops the per-column offsets and value type bytes, it uses less space per row, especially for tables with many columns or many NULL values. V2 is optimized for decoding the full row sequentially, which matches how YSQL reads rows.

### Example

Consider the following YSQL table and rows:

```plpgsql
CREATE TABLE t (k INT PRIMARY KEY, v1 INT, v2 TEXT, v3 BIGINT);
INSERT INTO t VALUES (1, 42, 'hello', 1000000);
INSERT INTO t VALUES (2, 42, NULL, NULL);
```

The packed value of each row has the following sizes:

| Row | V1 | V2 |
| :-- | :- | :- |
| `(1, 42, 'hello', 1000000)` | 34 bytes: 2-byte header, 12 bytes of offsets, and 20 bytes of column data | 21 bytes: 3-byte header and 18 bytes of column data |
| `(2, 42, NULL, NULL)` | 19 bytes: 2-byte header, 12 bytes of offsets, and 5 bytes of column data | 8 bytes: 3-byte header, a 1-byte null bitmap, and 4 bytes of column data |

### YCQL

YCQL tables always use the V1 format. V1 can store control fields, such as a time to live (TTL) and a write timestamp, with each column value. YCQL needs these fields to support per-column TTL and the `WRITETIME()` function, and the V2 format has no place to store them.

### Switch between formats

The [ysql_use_packed_row_v2](../../../reference/configuration/yb-tserver/#ysql-use-packed-row-v2) flag controls the format used for new YSQL packed rows. Both formats can exist in the same table, and DocDB reads V1 and V2 rows. Existing rows keep the format they were written in until a compaction repacks them, which happens only when a row has later column updates to merge or was written with an earlier schema version. You don't need to rewrite data when you enable or disable V2.

## Performance

Testing the packed row feature with different configurations showed significant performance gains:

* Sequential scans for table with 1 million rows was 2x faster with packed rows.
* Bulk ingestion of 1 million rows was 2x faster with packed rows.

## Limitations

Packed row for the YSQL API works across all features, including backup and restore, schema changes, and so on, subject to the following limitations:

* If you upgrade a universe that does not have packed row enabled to a version earlier than v2025.1, packed row for YSQL is not automatically enabled. This is due to a known limitation with xCluster universes, where the target universe might not be able to interpret the packed row unless it is upgraded first. {{<issue 21131>}}

* Packed row V2 is supported for the YSQL API only. YCQL tables always use the V1 format.

Packed row for the YCQL API is {{<tags/feature/tp>}}. There are no known limitations.
