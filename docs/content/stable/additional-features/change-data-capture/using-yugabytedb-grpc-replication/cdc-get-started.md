---
title: Get started with CDC in YugabyteDB
headerTitle: Get started
linkTitle: Get started
description: Start using CDC with gRPC replication in YugabyteDB.
headcontent: Get set up for using CDC in YugabyteDB
aliases:
  - /stable/explore/change-data-capture/cdc-get-started/
  - /stable/explore/change-data-capture/using-yugabytedb-grpc-replication/cdc-get-started/
menu:
  stable:
    parent: explore-change-data-capture-grpc-replication
    identifier: cdc-get-started
    weight: 10
type: docs
---

## Set up YugabyteDB for CDC

To set up YugabyteDB for use with the YugabyteDB gRPC connector, do the following:

- Create a database stream ID.

    Before you use the YugabyteDB connector to retrieve data change events from YugabyteDB, create a CDC stream.
    
    {{<tags/feature/ea idea="2762">}}Create and manage the stream using PostgreSQL replication slot commands (v2026.1.2.0 and later).

    You can also create a stream using the [yb-admin](../../../../admin/yb-admin/#create-change-data-stream) `create_change_data_stream` command.

    See [Create a gRPC CDC stream](#create-a-grpc-cdc-stream).

    Note that CDC currently only supports YSQL tables.

- Make sure the YB-Master and YB-TServer ports are open.

    The connector connects to the YB-Master and YB-TServer processes running on the YugabyteDB server. Make sure the ports on which these processes are running are open. The [default ports](../../../../reference/configuration/default-ports/) on which the processes run are `7100` and `9100` respectively.

- Monitor available disk space.

    The change records for CDC are read from the WAL. YugabyteDB CDC maintains checkpoints internally for each DB stream ID and garbage collects the WAL entries if those have been streamed to the CDC clients.

    If CDC lags or is away for some time, the disk usage may grow and cause instability. To avoid this scenario, if a stream is inactive for a configured amount of time, the WAL is garbage collected. For more information, see [Important configuration settings](#important-configuration-settings).

## Create a gRPC CDC stream

Create streams using one of the following methods:

- PostgreSQL replication slot interface (recommended for v2026.1.2.0 and later)
- yb-admin

### Using PostgreSQL replication slot syntax

{{<tags/feature/ea idea="2762">}}Create, list, and drop gRPC CDC streams using standard PostgreSQL replication slot commands and the special output plugin `yb_grpc` (available in v2026.1.2.0 and later). The stream is still consumed by the YugabyteDB gRPC connector, but the lifecycle (create, list, drop) uses familiar PostgreSQL tooling.

This capability is enabled automatically after you finalize a cluster upgrade to a supported version (v2026.1.2.0 and later). Creating a gRPC stream via PostgreSQL syntax is rejected until upgrade finalization completes.

Streams created this way omit the stream-level `record_type` option that older gRPC connectors expect. Before-image format is driven by each table's [replica identity](../../using-logical-replication/key-concepts/#replica-identity) instead. Use a gRPC connector version that supports replica-identity-driven streams when consuming a stream created via PostgreSQL syntax.

Connect to the database with ysqlsh (or any PostgreSQL client) and create a logical replication slot with the `yb_grpc` plugin as follows:

```sql
-- Create a gRPC CDC stream (after upgrade finalization)
SELECT * FROM pg_create_logical_replication_slot('my_grpc_slot', 'yb_grpc');
```

List the slot and obtain the stream ID to use in the connector's `database.streamid` property:

```sql
SELECT slot_name, plugin, yb_stream_id
FROM pg_replication_slots
WHERE slot_name = 'my_grpc_slot';
```

Drop the stream like any other replication slot:

```sql
SELECT pg_drop_replication_slot('my_grpc_slot');
```

You can also create the slot using the streaming replication protocol:

```sql
CREATE_REPLICATION_SLOT my_grpc_slot LOGICAL yb_grpc;
```

### Using yb-admin

{{< note title="Legacy workflow" >}}

Use `yb-admin create_change_data_stream` to create streams in versions earlier than v2026.1.2.0. For v2026.1.2.0 and later, PostgreSQL replication slot syntax is recommended for creating streams.

{{< /note >}}

You can use the [yb-admin](../../../../admin/yb-admin/#create-change-data-stream) `create_change_data_stream` command as follows:

```sh
yb-admin --master_addresses <master-addresses> \
  create_change_data_stream ysql.<database_name>
```

Streams created using yb-admin (and pre-existing streams backfilled after upgrade finalization) continue to use the `record_type` supplied at creation time for before-image format. They receive a replication slot name of the form `grpc_<stream_id>` and the `yb_grpc` plugin name, but they do not get a `replica_identity_map`.

## Deploy the YugabyteDB gRPC Connector

To stream data change events from YugabyteDB databases, follow these steps to deploy the YugabyteDB gRPC Connector:

- Download the Connector. You can download the connector from the [GitHub releases](https://github.com/yugabyte/debezium-connector-yugabytedb/releases).
- Install the Connector: Extract and install the connector archive in your Kafka Connect environment.
- Configure the Connector: Modify the connector configuration to suit your specific requirements.
- Start the Connector: Add the connector's configuration to Kafka Connect and start the connector.

For more details on connector configuration and deployment steps, refer to the [YugabyteDB gRPC Connector documentation](../debezium-connector-yugabytedb/).

## Serialization

{{< tabpane text=true >}}

  {{% tab header="Avro" lang="avro" %}}

The YugabyteDB source connector also supports AVRO serialization with schema registry. To use AVRO serialization, add the following configuration to your connector:

```json
{
  ...
  "key.converter":"io.confluent.connect.avro.AvroConverter",
  "key.converter.schema.registry.url":"http://host-url-for-schema-registry:8081",
  "value.converter":"io.confluent.connect.avro.AvroConverter",
  "value.converter.schema.registry.url":"http://host-url-for-schema-registry:8081"
  ...
}
```

  {{% /tab %}}

  {{% tab header="JSON" lang="json" %}}

For JSON schema serialization, you can use the [Kafka JSON Serializer](https://mvnrepository.com/artifact/io.confluent/kafka-json-serializer) and equivalent de-serializer. After downloading and including the required `JAR` file in the Kafka-Connect environment, you can directly configure the CDC source and sink connectors to use this converter.

For source connectors:

```json
{
  ...
  "value.serializer":"io.confluent.kafka.serializers.KafkaJsonSerializer",
  ...
}
```

For sink connectors:

```json
{
  ...
  "value.deserializer":"io.confluent.kafka.serializers.KafkaJsonDeserializer",
  ...
}
```

  {{% /tab %}}

  {{% tab header="Protobuf" lang="protobuf" %}}

To use the [protobuf](http://protobuf.dev) format for the serialization/de-serialization of the Kafka messages, you can use the [Protobuf Converter](https://www.confluent.io/hub/confluentinc/kafka-connect-protobuf-converter). After downloading and including the required `JAR` files in the Kafka-Connect environment, you can directly configure the CDC source and sink connectors to use this converter.

```json
{
  ...,
  config: {
    ...,
     "key.converter": "io.confluent.connect.protobuf.ProtobufConverter",
     "value.converter": "io.confluent.connect.protobuf.ProtobufConverter"
  }
}
```

  {{% /tab %}}

{{< /tabpane >}}

## Before image

Before image refers to the state of the row _before_ the change event occurred. The YugabyteDB connector sends the before image of the row when the stream is configured for it. It is populated for UPDATE and DELETE events. For INSERT events, before image doesn't make sense as the change record itself is in the context of new row insertion.

How you enable before image depends on how the [stream was created](#create-a-grpc-cdc-stream):

- **PostgreSQL replication slot syntax (`yb_grpc`)**: Before-image format is driven by each table's [replica identity](../../using-logical-replication/key-concepts/#replica-identity) at stream creation time (captured in the stream's `replica_identity_map`). Set the desired replica identity on tables before you create the slot (for example, `ALTER TABLE ... REPLICA IDENTITY FULL`).
- **yb-admin `create_change_data_stream`**: Before image is controlled by the stream-level `record_type` (before-image mode) you pass when creating the stream. See [Before image modes](#before-image-modes) and [Enabling before image](../../../../admin/yb-admin/#enabling-before-image).

Yugabyte uses multi-version concurrency control (MVCC) mechanism, and compacts data at regular intervals. The compaction or the history retention is controlled by the [history retention interval flag](../../../../reference/configuration/yb-tserver/#timestamp-history-retention-interval-sec). However, when before image is enabled for a database, YugabyteDB adjusts the history retention for that database based on the most lagging active CDC stream so that the previous row state is retained, and available. Consequently, in the case of a lagging CDC stream, the amount of space required for the database grows as more data is retained. On the other hand, older rows that are not needed for any of the active CDC streams are identified and garbage collected.

Schema version that is currently being used by a CDC stream will be used to frame before and current row images.

{{< tip title="Use transformers" >}}

Add a transformer in the source connector while using with before image; you can add the following property directly to your configuration:

```properties
...
"transforms":"unwrap,extract",
"transforms.unwrap.type":"io.debezium.connector.yugabytedb.transforms.PGCompatible",
"transforms.unwrap.drop.tombstones":"false",
"transforms.extract.type":"io.debezium.transforms.ExtractNewRecordState",
"transforms.extract.drop.tombstones":"false",
...
```

{{< /tip >}}

After you've enabled before image and are using the suggested transformers, the effect of an update statement with the record structure is as follows:

```sql
UPDATE customers SET email = 'service@example.com' WHERE id = 1;
```

```output.json {hl_lines=[4,9,14,28]}
{
  "schema": {...},
  "payload": {
    "before": { --> 1
      "id": 1,
      "name": "Vaibhav Kushwaha",
      "email": "vaibhav@example.com"
    }
    "after": { --> 2
      "id": 1,
      "name": "Vaibhav Kushwaha",
      "email": "service@example.com"
    },
    "source": { --> 3
      "version": "1.9.5.y.11",
      "connector": "yugabytedb",
      "name": "dbserver1",
      "ts_ms": 1775704408457,
      "snapshot": "false",
      "db": "yugabyte",
      "sequence": "[null,\"1:5::0:0\"]",
      "schema": "public",
      "table": "customers",
      "txId": "",
      "lsn": "1:5::0:0",
      "xmin": null
    },
    "op": "u", --> 4
    "ts_ms": 1775704408463,
    "transaction": null
  }
}
```

The highlighted fields in the update event are:

| Item | Field name | Description |
| :--- | :--------- | :---------- |
| 1 | before | The value of the row before the update operation. |
| 2 | after | Specifies the state of the row after the change event occurred. In this example, the value of `email` has changed to `service@example.com`. |
| 3 | source | Mandatory field that describes the source metadata for the event. This has the same fields as a create event, but some values are different. The source metadata includes: <ul><li> Debezium version <li> Connector type and name <li> Database and table that contains the new row <li> Schema name <li> If the event was part of a snapshot (always `false` for update events) <li> ID of the transaction in which the operation was performed <li> Offset of the operation in the database log <li> Timestamp for when the change was made in the database </ul> |
| 4 | op | In an update event, this field's value is `u`, signifying that this row changed because of an update. |

### Before image modes

The following record types apply to streams created using [yb-admin](../../../../admin/yb-admin/#enabling-before-image) `create_change_data_stream`. For streams created using the `yb_grpc` replication slot plugin, use [replica identity](../../using-logical-replication/key-concepts/#replica-identity) instead.

YugabyteDB supports the following record types in the context of before image:

- ALL
- FULL_ROW_NEW_IMAGE
- MODIFIED_COLUMNS_OLD_AND_NEW_IMAGES
- CHANGE

Consider the following employee table into which a row is inserted, subsequently updated, and deleted:

```sql
create table employee (employee_id int primary key, employee_name varchar, employee_dept text);

insert into employee values(1001, 'Alice', 'Packaging');

update employee set employee_name='Bob' where employee_id=1001;

delete from employee where employee_id=1001;
```

CDC records for update and delete statements without enabling before image (that is, the default record type `CHANGE`) would be as follows:

<table>
<tr>
<td> CDC record for UPDATE: </td> <td> CDC record for DELETE: </td>
</tr>

<tr>
<td>

<pre>
{
  "before": null,
  "after": {
    "employee_id": {
        "value": 1001,
        "set": true
    },
    "employee_name": {
      "value": "Bob",
      "set": true
    },
    "employee_dept": null
  }
  "op": "u"
}
</pre>
</td>

<td>

<pre>
{
  "before": {
    "employee_id": {
      "value": 1001,
      "set": true
    },
    "employee_name": null,
    "employee_dept": null
  },
  "after": null,
  "op": "d"
}
</pre>

</td> </tr> </table>

For record type `ALL`, the update and delete records look like the following:

<table>
<tr>
<td> CDC record for UPDATE: </td> <td> CDC record for DELETE: </td>
</tr>

<tr>
<td>

<pre>
{
  "before": {
    "employee_id": {
      "value": 1001,
      "set": true
    },
    "employee_name": {
      "value": "Alice",
      "set": true
    },
    "employee_dept": {
      "value": "Packaging",
      "set": true
    }
  },
  "after": {
    "employee_id": {
      "value": 1001,
      "set": true
    },
    "employee_name": {
      "value": "Bob",
      "set": true
    },
    "employee_dept": {
      "value": "Packaging",
      "set": true
    }
  },
  "op": "u"
}
</pre>
</td>

<td>

<pre>
{
  "before": {
    "employee_id": {
      "value": 1001,
      "set": true
    },
    "employee_name": {
      "value": "Bob",
      "set": true
    },
    "employee_dept": {
      "value": "Packaging",
      "set": true
    }
  },
  "after": null,
  "op": "d"
}
</pre>

</td> </tr> </table>

For record type `FULL_ROW_NEW_IMAGE`, the update and delete records look like the following:

<table>
<tr>
<td> CDC record for UPDATE: </td> <td> CDC record for DELETE: </td>
</tr>

<tr>
<td>

<pre>
{
  "before": null,
  "after": {
    "employee_id": {
      "value": 1001,
      "set": true
    },
    "employee_name": {
      "value": "Bob",
      "set": true
    },
    "employee_dept": {
      "value": "Packaging",
      "set": true
    }
  },
  "op": "u"
}
</pre>
</td>

<td>

<pre>
{
  "before": {
    "employee_id": {
      "value": 1001,
      "set": true
    },
    "employee_name": {
      "value": "Bob",
      "set": true
    },
    "employee_dept": {
      "value": "Packaging",
      "set": true
    }
  },
  "after": null,
  "op": "d"
}
</pre>

</td> </tr> </table>

For record type `MODIFIED_COLUMNS_OLD_AND_NEW_IMAGES`, the update and delete records look like the following:

<table>
<tr>
<td> CDC record for UPDATE: </td> <td> CDC record for DELETE: </td>
</tr>

<tr>
<td>

<pre>
{
  "before": {
    "employee_id": {
      "value": 1001,
      "set": true
    },
    "employee_name": {
      "value": "Alice",
      "set": true
    }
  },
  "after": {
    "employee_id": {
      "value": 1001,
      "set": true
    },
    "employee_name": {
      "value": "Bob",
      "set": true
    }
  },
  "op": "u"
}
</pre>
</td>

<td>

<pre>
{
  "before": {
    "employee_id": {
      "value": 1001,
      "set": true
    }
  },
  "after": null,
  "op": "d"
}
</pre>

</td> </tr> </table>

### Updating or deleting a row inserted in the same transaction

By default, if a row is updated or deleted in the same transaction in which it was inserted, CDC cannot retrieve the before-image values for the UPDATE / DELETE event, because the before-image is derived only from the row's last committed state (the value before the transaction began), and no such state exists yet. If the before image record type is not CHANGE, then CDC will throw an error while processing such events.

You can handle this scenario in one of two ways:

- **Populate the actual intra-transactional before-image (recommended).** Set the YB-TServer flag [cdc_enable_intra_transactional_before_image](../../../../reference/configuration/yb-tserver/#cdc-enable-intra-transactional-before-image) to true. CDC then reads the row's effective value immediately before the operation, including changes made earlier in the same transaction, so the UPDATE / DELETE no longer errors and its before-image reports the real value instead of being unavailable. This also applies when a row is modified multiple times in one transaction: each UPDATE / DELETE reports the value written by the preceding operation as its before-image.

  For example:

  ```sql
  BEGIN;
    INSERT INTO t (id, v) VALUES (1, 10);
    UPDATE t SET v = 20 WHERE id = 1;   -- before-image of v: 10
    UPDATE t SET v = 30 WHERE id = 1;   -- before-image of v: 20
    DELETE FROM t WHERE id = 1;         -- before-image of v: 30
  COMMIT;
  ```

- **Emit a null before-image (fallback).** Set the YB-TServer flag [cdc_send_null_before_image_if_not_exists](../../../../reference/configuration/yb-tserver/#cdc-send-null-before-image-if-not-exists) to true. With this flag enabled, CDC sends a null before-image for such events instead of failing with an error. The before-image is not populated with the intra-transactional value. This is a runtime flag, so it can be changed without a YB-TServer restart.

  For example:

  ```sql
  BEGIN;
    INSERT INTO t (id, v) VALUES (1, 10);
    UPDATE t SET v = 20 WHERE id = 1;   -- before-image of v: null
    UPDATE t SET v = 30 WHERE id = 1;   -- before-image of v: null
    DELETE FROM t WHERE id = 1;         -- before-image of v: null
  COMMIT;
  ```

The two flags are complementary and can be set together; they are not mutually exclusive. `cdc_enable_intra_transactional_before_image` takes precedence: CDC first attempts to read the intra-transactional before-image, and for a row inserted and then updated or deleted in the same transaction this read succeeds, so the actual value is used. `cdc_send_null_before_image_if_not_exists` acts only as a fallback, sending a null before-image if CDC still cannot find one after that read.

## Schema evolution

Table schema is needed for decoding and processing the changes and populating CDC records. Thus, older schemas are retained if CDC streams are lagging. Also, older schemas that are not needed for any of the existing active CDC streams are garbage collected. In addition, if before image is enabled, the schema needed for populating before image is also retained. The YugabyteDB source connector caches schema at the tablet level. This means that for every tablet the connector has a copy of the current schema for the tablet it is polling the changes for. As soon as a DDL command is executed on the source table, the CDC service emits a record with the new schema for all the tablets. The YugabyteDB source connector then reads those records and modifies its cached schema gracefully.

{{< warning title="No backfill support" >}}

If you alter the schema of the source table to add a default value for an existing column, the connector will NOT emit any event for the schema change. The default value will only be published in the records created after schema change is made. In such cases, it is recommended to alter the schema in your sinks to add the default value there as well.

{{< /warning >}}

Consider the following employee table (with schema version 0 at the time of table creation) into which a row is inserted, followed by a DDL resulting in schema version 1 and an update of the row inserted, and subsequently another DDL incrementing the schema version to 2. If a CDC stream created for the employee table lags and is in the process of streaming the update, corresponding schema version 1 is used for populating the update record.

```sql
create table employee(employee_id int primary key, employee_name varchar); // schema version 0

insert into employee values(1001, 'Alice');

alter table employee add dept_id int; // schema version 1

update employee set dept_id=9 where employee_id=1001; // currently streaming record corresponding to this update

alter table employee add dept_name varchar; // schema version 2
```

Update CDC record would be as follows:

```json
CDC record for UPDATE (using schema version 1):
{
  "before": {
    "public.employee.Value":{
      "employee_id": {
        "value": 1001
      },
      "employee_name": {
        "employee_name": {
          "value": {
            "string": "Alice"
          }
        }
      },
      "dept_id": null
    }
  },

  "after": {   "public.employee.Value":{
        "employee_id": {
          "value": 1001
        },
        "employee_name": {
          "employee_name": {
            "value": {
              "string": "Alice"
            }
          }
        },
        "dept_id": {
          "dept_id": {
            "value": {
              "int": 9
            }
          }
        }
      }
    },
    "op": "u"
}
```

## Colocated tables

YugabyteDB supports streaming of changes from [colocated tables](../../../../additional-features/colocation/). The connector can be configured with regular configuration properties and deployed for streaming.

{{< note title="Note" >}}

If a connector is already streaming a set of colocated tables from a database and if a new table is created in the same database, you cannot deploy a new connector for this newly created table.

To stream the changes for the new table, delete the existing connector and deploy it again with the updated configuration property after adding the new table to `table.include.list`.

{{< /note >}}

## Important configuration settings

You can use several flags to fine-tune YugabyteDB's CDC behavior. These flags are documented in the [Change data capture flags](../../../../reference/configuration/yb-tserver/#change-data-capture-cdc-flags) section of the YB-TServer reference and [Change data capture flags](../../../../reference/configuration/yb-master/#change-data-capture-cdc-flags) section of the YB-Master reference. The following flags are particularly important for configuring CDC:

- [cdc_intent_retention_ms](../../../../reference/configuration/yb-tserver/#cdc-intent-retention-ms) - Controls retention of intents, in ms. If a request for change records is not received for this interval, un-streamed intents are garbage collected and the CDC stream is considered expired. This expiry is not reversible, and the only course of action would be to create a new CDC stream. The default value of this flag is 8 hours (8 x 3600 x 1000 ms).

- [cdc_wal_retention_time_secs](../../../../reference/configuration/yb-master/#cdc-wal-retention-time-secs) - Controls how long WAL is retained, in seconds. This is irrespective of whether a request for change records is received or not. The default value of this flag is 8 hours (28800 seconds).

- [cdc_snapshot_batch_size](../../../../reference/configuration/yb-tserver/#cdc-snapshot-batch-size) - This flag's default value is 250 records included per batch in response to an internal call to get the snapshot. If the table contains a very large amount of data, you may need to increase this value to reduce the amount of time it takes to stream the complete snapshot. You can also choose not to take a snapshot by modifying the [Debezium](../debezium-connector-yugabytedb/) configuration.

- [cdc_max_stream_intent_records](../../../../reference/configuration/yb-tserver/#cdc-max-stream-intent-records) - Controls how many intent records can be streamed in a single `GetChanges` call. Essentially, intents of large transactions are broken down into batches of size equal to this flag, hence this controls how many batches of `GetChanges` calls are needed to stream the entire large transaction. The default value of this flag is 1680, and transactions with intents less than this value are streamed in a single batch. The value of this flag can be increased, if the workload has larger transactions and CDC throughput needs to be increased. Note that high values of this flag can increase the latency of each `GetChanges` call.

## Retain data for longer durations

The following flags control the retention of data required by CDC:

- `cdc_wal_retention_time_secs` (default: 28800s)
- `cdc_intent_retention_ms` (default: 28800000ms)

`cdc_intent_retention_ms` must be no larger than `cdc_wal_retention_time_secs * 1000`. Equal values are valid, and the defaults (8 hours) are equal. When you change the flags at runtime, set them in an order that keeps intent retention no larger than WAL retention: to increase retention, raise `cdc_wal_retention_time_secs` first; to decrease it, lower `cdc_intent_retention_ms` first. A runtime change that violates the constraint is rejected, and the running process is not affected. A YB-Master or YB-TServer doesn't start when its own flags violate this constraint, and the log reports `Must be no larger than cdc_wal_retention_time_secs * 1000` or `Must be at least cdc_intent_retention_ms (in seconds)`, depending on which flag is out of range.

Starting from v2024.2.1, the default data retention for CDC is 8 hours, with support for maximum retention up to 24 hours. Prior to v2024.2.1, the default retention for CDC is 4 hours.

{{< warning title="Important" >}}
When using ALL, FULL_ROW_NEW_IMAGE, or MODIFIED_COLUMNS_OLD_AND_NEW_IMAGES before image modes, CDC preserves previous row values for UPDATE and DELETE operations. This is done by retaining history for each row in the database through a suspension of the compaction process. Compaction is halted by setting retention barriers to prevent cleanup of history for those rows that are yet to be streamed to the CDC client. These retention barriers are dynamically managed and advanced only after the CDC events are streamed and explicitly acknowledged by the client, thus allowing compaction of streamed rows.

The [cdc_intent_retention_ms](../../../../reference/configuration/yb-tserver/#cdc-intent-retention-ms) flag governs the maximum retention period (default 8 hours). Be aware that any interruption in CDC consumption for extended periods using these before image modes may degrade read performance. This happens because compaction activities are halted in the database when these before image modes are used, leading to inefficient key lookups as reads must traverse multiple SST files.
{{< /warning >}}

## Content-based routing

By default, the connector streams all of the change events that it reads from a table to a single static topic. However, you may want to re-route the events into different Kafka topics based on the event's content. You can do this using the Debezium `ContentBasedRouter`. But first, two additional dependencies need to be placed in the Kafka-Connect environment. These are not included in the official _yugabyte-debezium-connector_ for security reasons. These dependencies are:

- Debezium routing SMT (Single Message Transform)
- Groovy JSR223 implementation (or other scripting languages that integrate with [JSR 223](https://jcp.org/en/jsr/detail?id=223))

To get started, you can rebuild the _yugabyte-debezium-connector_ image including these dependencies. The following shows what the Dockerfile would look like:

```Dockerfile
FROM quay.io/yugabyte/debezium-connector:latest
# Add the required jar files for content based routing
RUN cd $KAFKA_CONNECT_YB_DIR && curl -so debezium-scripting-2.1.2.Final.jar https://repo1.maven.org/maven2/io/debezium/debezium-scripting/2.1.2.Final/debezium-scripting-2.1.2.Final.jar
RUN cd $KAFKA_CONNECT_YB_DIR && curl -so groovy-4.0.9.jar  https://repo1.maven.org/maven2/org/apache/groovy/groovy/4.0.9/groovy-4.0.9.jar
RUN cd $KAFKA_CONNECT_YB_DIR && curl -so groovy-jsr223-4.0.9.jar  https://repo1.maven.org/maven2/org/apache/groovy/groovy-jsr223/4.0.9/groovy-jsr223-4.0.9.jar
```

To configure a content-based router, you need to add the following lines to your connector configuration:

```json
{
  ...,
  config: {
    ...,
    "transforms": "router",
    "transforms.router.type": "io.debezium.transforms.ContentBasedRouter",
    "transforms.router.language": "jsr223.groovy",
    "transforms.router.topic.expression": "<routing-expression>",
  }
}
```

The `<routing-expression>` contains the logic for routing of the events. For example, if you want to re-route the events based on the `country` column in user's table, you may use a expression similar to the following:

```regexp
value.after != null ? (value.after?.country?.value == '\''UK'\'' ? '\''uk_users'\'' : null) : (value.before?.country?.value == '\''UK'\'' ? '\''uk_users'\'' : null)"
```

This expression checks if the value of the row after the operation has the country set to `UK`. If _yes_, then the expression returns `uk_users`. If _no_, it returns _null_, and in case the row after the operation is _null_ (for example, in a "delete" operation), the expression also checks for the same condition on row values before the operation. The value that is returned determines which new Kafka Topic will receive the re-routed event. If it returns _null_, the event is sent to the default topic.

For more advanced routing configuration, refer to the [Debezium documentation](https://debezium.io/documentation/reference/stable/transformations/content-based-routing.html) on content-based routing.

## CDC with point-in-time recovery

[Point-in-time recovery](../../../../manage/backup-restore/point-in-time-recovery/) (PITR) provides the ability to recover data to a specific point in time. For databases and tables with CDC configured, you need to create new streams after a [Rewind](../../../../manage/backup-restore/point-in-time-recovery/rewind/) is complete, and start streaming from that point. Creating new streams ensures that you start streaming from the correct checkpoints.
