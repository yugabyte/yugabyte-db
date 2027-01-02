---
title: Use DBine with YugabyteDB YSQL
headerTitle: DBine
linkTitle: DBine
description: Use DBine to explore and query YugabyteDB YSQL.
menu:
  stable_integrations:
    identifier: dbine
    parent: tools
    weight: 55
tags:
  feature: community
type: docs
---

{{< readfile "/stable/integrations/tools/include-community-note.md" >}}

[DBine](https://dbine.com) is a free, open source (Apache 2.0 licensed) desktop database manager for Windows, macOS, and Linux, which works with many databases and cloud services in the same window. DBine has a YugabyteDB connection type that connects to YugabyteDB YSQL using the PostgreSQL wire protocol. This guide was contributed by the DBine maintainers, and was last updated for DBine 1.8.0.

![DBine query editor connected to YugabyteDB](/images/develop/tools/dbine/dbine-query-editor.png)

## Before you begin

Your YugabyteDB cluster should be up and running. Refer to [YugabyteDB prerequisites](../#yugabytedb-prerequisites).

## Install DBine

Download and install DBine from the [releases page](https://github.com/addlayer-io/dbine/releases).

## Create a connection

To connect DBine to a YugabyteDB cluster:

1. In DBine, click **New connection**.
1. Select **YugabyteDB** from the list of engines.
1. Fill in the [connection parameters](../#connection-parameters). The port defaults to 5433 for YSQL.
1. For YugabyteDB Aeon clusters, in the **SSL/TLS** settings, keep the SSL mode set to `verify-full` and select the downloaded `root.crt` as the CA certificate; Aeon requires TLS.
1. Click **Test connection** to verify, then **Save and connect**.

The connection appears in the **Explorer**. You can browse databases, schemas, tables, views, columns, and indexes, and right-click a database and choose **New query** to run SQL and view the results. Right-click the connection and choose **Monitor** to see the cluster's nodes, sessions, and database sizes.

## What's next

For details on using DBine with YugabyteDB, refer to the [DBine YugabyteDB documentation](https://dbine.com/en/engines/yugabytedb).

YugabyteDB includes sample databases for you to explore. Refer to [Sample datasets](/stable/develop/sample-data/).
