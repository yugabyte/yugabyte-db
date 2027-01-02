---
title: Use MijaScope with YugabyteDB YSQL
headerTitle: MijaScope
linkTitle: MijaScope
description: Use MijaScope to query YugabyteDB YSQL data and build dashboards.
menu:
  stable_integrations:
    identifier: mijascope
    parent: tools
    weight: 72
tags:
  feature: community
type: docs
---

{{< readfile "/stable/integrations/tools/include-community-note.md" >}}

[MijaScope](https://github.com/XJOC/mijhar) is an open source (MIT licensed), self-hosted tool for SQL questions and dashboards, used in a web browser. It runs only queries that read. It connects to YugabyteDB YSQL as a PostgreSQL database. Its visual question builder does not work with PostgreSQL connections, so you write questions for YugabyteDB in SQL.

![MijaScope bar chart of revenue by product category from YugabyteDB data](/images/develop/tools/mijascope/mijascope-question.png)

## Before you begin

Your YugabyteDB cluster should be up and running. Refer to [YugabyteDB prerequisites](../#yugabytedb-prerequisites).

## Install MijaScope

MijaScope takes the connection address from an environment variable. Set it, and then run the container. Replace the user, password, host and database with your own [connection parameters](../#connection-parameters); use port 5433 for YSQL.

```sh
export SALES_DB_URL='postgres://yugabyte:yugabyte@host.docker.internal:5433/yugabyte'
docker run -d --name mijhar -p 127.0.0.1:8080:8080 -v mijhar-data:/var/lib/mijhar \
  -e SALES_DB_URL ghcr.io/xjoc/mijhar:v2.20.2
```

On Linux without Docker Desktop, also add `--add-host=host.docker.internal:host-gateway` to the `docker run` command, before the image name. The application and the image use the name Mijhar.

## Create a connection

1. Open <http://localhost:8080>, enter your email, name, and password, and select **Create admin account**.
1. Select **Add database**.
1. In the **Name** field, enter a display name, and for **Database type**, select **PostgreSQL**.
1. In **Environment variable name for the connection URL**, enter `SALES_DB_URL`, and in **Schema name**, enter `public`.
1. Select **Add database**, and wait for **Database added, and the connection works**.

## Run a query

The following example uses the [Retail Analytics](/stable/develop/sample-data/retail-analytics/) sample dataset, loaded in the `public` schema.

1. Select **New**, then **SQL query**.
1. Enter the following query, and select **Run**:

    ```sql
    SELECT p.category, ROUND(SUM(o.total)::numeric, 2) AS revenue
    FROM orders o
    JOIN products p ON p.id = o.product_id
    GROUP BY p.category
    ORDER BY revenue DESC;
    ```

1. Select **Charts and options**, and under **Display type**, select **Bars**.
1. Enter a name in the **Question name** field, select **Save question**, and then select **Save**.

To put the question on a dashboard, select **Add to a dashboard**.

## What's next

For details on using MijaScope, refer to the [MijaScope installation guide](https://github.com/XJOC/mijhar/blob/main/docs/deploy/install.md).

YugabyteDB includes sample databases for you to explore. Refer to [Sample datasets](/stable/develop/sample-data/).
