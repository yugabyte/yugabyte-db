---
title: Use OLake with YugabyteDB YSQL
headerTitle: OLake
linkTitle: OLake
description: Use OLake Go to sync YugabyteDB YSQL tables to Apache Iceberg.
menu:
  stable_integrations:
    identifier: olake
    parent: integrations-other
    weight: 571
tags:
  feature: community
type: docs
---

{{< readfile "/stable/integrations/tools/include-community-note.md" >}}

[OLake Go](https://olake.io/docs/) is an open-source EL (Extract-Load) platform that writes Apache Iceberg tables or Parquet files to object storage. Its PostgreSQL source connects to YugabyteDB YSQL using the PostgreSQL wire protocol, reads a table with a full load, and then reads new rows with incremental syncs. This guide was contributed by the OLake team.

This guide was written for OLake Go v1.3.1 and tested with YugabyteDB v2026.1.3.3.

## Before you begin

- Your YugabyteDB cluster should be up and running. Refer to [YugabyteDB prerequisites](/stable/integrations/tools/#yugabytedb-prerequisites).
- Docker is installed. OLake Go runs as a Docker image.
- You have an Apache Iceberg catalog with object storage that OLake Go can write to, for example a REST catalog with S3 or MinIO. For a local setup, see the Docker Compose file in the [OLake REST catalog documentation](https://olake.io/docs/writers/iceberg/catalog/rest/).

## Create a user and a table

Connect to your cluster using ysqlsh as the `yugabyte` user, and create a user for OLake Go with read access to the `public` schema:

```sql
CREATE USER olake_user WITH PASSWORD '<password>';
GRANT CONNECT ON DATABASE yugabyte TO olake_user;
GRANT USAGE ON SCHEMA public TO olake_user;
GRANT SELECT ON ALL TABLES IN SCHEMA public TO olake_user;
ALTER DEFAULT PRIVILEGES IN SCHEMA public GRANT SELECT ON TABLES TO olake_user;
```

If you don't have a table to sync, create one with sample data:

```sql
CREATE TABLE orders (
  order_id INT PRIMARY KEY,
  customer TEXT,
  amount   NUMERIC(10,2),
  status   TEXT
);

INSERT INTO orders
SELECT g, 'customer_' || g, g * 10.5, 'new'
FROM generate_series(1, 100) AS g;
```

## Configure OLake Go

OLake Go reads its settings from JSON files in one folder, and the OLake Go Docker image reads that folder from `/mnt/config`.

1. Create a folder for the OLake Go files, and in it, create `source.json` with your [connection parameters](/stable/integrations/tools/#connection-parameters):

    ```json
    {
      "host": "<host>",
      "port": 5433,
      "database": "yugabyte",
      "username": "olake_user",
      "password": "<password>",
      "schemas": ["public"],
      "ssl": { "mode": "disable" },
      "max_threads": 3
    }
    ```

    OLake Go runs in a container, so `localhost` is the container itself. If YugabyteDB runs on the same machine as Docker, set `host` to `host.docker.internal`. If your cluster uses TLS, set the `ssl` field as described in the [OLake Go PostgreSQL source documentation](https://olake.io/docs/connectors/postgres/).

    The configuration has no `update_method` block. That block turns on CDC, so omit it for Full Refresh and Incremental only.

1. In the same folder, create `destination.json`. For a REST catalog with S3-compatible storage:

    ```json
    {
      "type": "ICEBERG",
      "writer": {
        "catalog_type": "rest",
        "catalog_name": "olake_iceberg",
        "rest_catalog_url": "http://<REST_ENDPOINT>:8181",
        "iceberg_s3_path": "s3://<BUCKET_NAME>",
        "s3_endpoint": "http://<S3_ENDPOINT>:9090",
        "aws_region": "<AWS_REGION>",
        "aws_access_key": "<AWS_ACCESS_KEY>",
        "aws_secret_key": "<AWS_SECRET_KEY>",
        "arrow_writes": false
      }
    }
    ```

1. From the folder, check the connection:

    ```sh
    docker run -v "$PWD:/mnt/config" olakego/source-postgres:v1.3.1 \
      check --config /mnt/config/source.json
    ```

    The output includes `"status":"SUCCEEDED"`.

1. Discover the tables:

    ```sh
    docker run -v "$PWD:/mnt/config" olakego/source-postgres:v1.3.1 \
      discover --config /mnt/config/source.json
    ```

    Discover writes `selected_streams.json`, `available_streams.json`, and `streams.json` to the folder.

1. Replace the content of `selected_streams.json` with the tables to sync. For `orders`:

    ```json
    {
      "selected_streams": {
        "public": [
          {
            "stream_name": "orders",
            "sync_mode": "incremental",
            "cursor_field": "order_id",
            "chunk_column": "order_id",
            "partition_regex": "",
            "normalization": true
          }
        ]
      }
    }
    ```

    - `sync_mode`: `incremental` starts with a full-refresh, then in subsequent syncs reads only rows where the cursor field value is greater than the last synced cursor field value.
    - `cursor_field`: a column used to track which records have been synced, such as `order_id`.
    - `chunk_column`: an integer column of the primary key. OLake Go splits the first load of a table into ranges of this column. By default, OLake Go splits it using the `ctid` system column, which YugabyteDB doesn't support, and the sync fails with `ERROR: system column "ctid" is not supported yet (SQLSTATE 0A000)`.

## Sync the table

1. Run the first sync:

    ```sh
    docker run -v "$PWD:/mnt/config" olakego/source-postgres:v1.3.1 \
      sync --config /mnt/config/source.json \
      --selected-streams /mnt/config/selected_streams.json \
      --available-streams /mnt/config/available_streams.json \
      --destination /mnt/config/destination.json
    ```

    The output includes `Total records read: 100`. OLake Go creates the Iceberg table `orders` in the namespace `postgres_yugabyte_public`, and saves its position in `state.json` in the folder.

1. Add rows to the table:

    ```sql
    INSERT INTO orders
    SELECT g, 'customer_' || g, g * 10.5, 'new'
    FROM generate_series(101, 105) AS g;
    ```

1. Run the sync again with `--state`:

    ```sh
    docker run -v "$PWD:/mnt/config" olakego/source-postgres:v1.3.1 \
      sync --config /mnt/config/source.json \
      --selected-streams /mnt/config/selected_streams.json \
      --available-streams /mnt/config/available_streams.json \
      --destination /mnt/config/destination.json \
      --state /mnt/config/state.json
    ```

    The output includes `Total records read: 5`: OLake Go reads only the new rows. Query the Iceberg table from any engine connected to your catalog to see all 105 rows.

## Limitations

- OLake Go's change data capture modes don't work with YugabyteDB. They fail with `ERROR: pg_current_wal_lsn() is not yet supported (SQLSTATE 0A000)`, because YugabyteDB doesn't support `pg_current_wal_lsn()` (see [Limitations](/stable/additional-features/change-data-capture/using-logical-replication/#limitations)).
- With an auto-increment cursor field such as `order_id`, only new rows are synced. Updates or deletes to existing rows are not tracked because their `order_id` value doesn't change. To pick them up, set `sync_mode` to `full_refresh`, which re-copies the entire table, and run the sync again.
