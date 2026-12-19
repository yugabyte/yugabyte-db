---
title: Use schemagate with YugabyteDB YSQL
headerTitle: schemagate
linkTitle: schemagate
description: Use schemagate to give AI assistants only the YugabyteDB tables a question needs.
menu:
  stable_integrations:
    identifier: schemagate
    parent: tools
    weight: 66
tags:
  feature: community
type: docs
---

{{< readfile "/stable/integrations/tools/include-community-note.md" >}}

[schemagate](https://github.com/ashishsinha1602/schemagate) is an open source (Apache-2.0 licensed) Python package and MCP server for asking questions about a database in plain English. When an AI assistant such as Claude, ChatGPT, or GitHub Copilot writes SQL, schemagate gives it only the tables and columns that question needs, instead of the whole schema, and runs the resulting query as a single read-only `SELECT`. Because YugabyteDB is PostgreSQL-compatible, schemagate connects to YugabyteDB YSQL using the PostgreSQL wire protocol, the same way it connects to PostgreSQL.

## Before you begin

Your YugabyteDB cluster should be up and running. Refer to [YugabyteDB prerequisites](../#yugabytedb-prerequisites).

You need Python 3.10 or later, or [uv](https://docs.astral.sh/uv/) to run the MCP server without installing it.

Connect schemagate with a user that can only read. schemagate checks every query before it runs and runs it in a read-only transaction, which YugabyteDB enforces, but a read-only user is the simplest guarantee.

Until a table has been analyzed, YugabyteDB reports its row estimate as -1, so schemagate can't tell a large table from an empty one. For tables you have just loaded, run `ANALYZE` or wait for YugabyteDB's [Auto Analyze service](https://docs.yugabyte.com/stable/additional-features/auto-analyze/) to catch up.

## Install schemagate

```sh
pip install "schemagate[postgres]"
```

The `postgres` extra installs the psycopg driver, which schemagate uses for YugabyteDB.

## Connect to YugabyteDB

schemagate takes a SQLAlchemy connection URL. Use port 5433 for YSQL, not the PostgreSQL default of 5432:

```output
postgresql+psycopg://<user>:<password>@<host>:5433/yugabyte
```

For YugabyteDB Aeon clusters, add the cluster certificate, as Aeon requires TLS:

```output
postgresql+psycopg://<user>:<password>@<host>:5433/yugabyte?sslmode=verify-full&sslrootcert=<path-to-root.crt>
```

## Use schemagate from Python

```python
from schemagate import Catalog

catalog = Catalog().bootstrap("postgresql+psycopg://yugabyte@127.0.0.1:5433/yugabyte", schemas=["public"])
selection = catalog.select("Which country had the most delivered orders?")
print(selection.table_names)        # the tables this question needs
print(selection.prompt_fragment())  # their DDL, ready to put in a prompt
```

On a YugabyteDB 2026.1 test database with 190 tables (a 10-table shop schema plus 180 unrelated tables), schemagate read the catalog in about 13 seconds. For each of six shop questions, it returned every table the question needed and at most two of the 180 unrelated tables. The DDL for all 190 tables is about 7,100 tokens; the DDL schemagate returned was about 540 tokens per question on average (tokens estimated as characters divided by 4).

## Use schemagate with an AI assistant (MCP)

Run the MCP server with [uv](https://docs.astral.sh/uv/) and point it at your cluster. For Claude Desktop, Cursor, and other MCP clients, add the following under `mcpServers` in the app's MCP settings:

```json
{
  "schemagate": {
    "command": "uvx",
    "args": ["schemagate-mcp"],
    "env": {
      "SCHEMAGATE_DATABASE_URL": "postgresql+psycopg://<user>:<password>@<host>:5433/yugabyte"
    }
  }
}
```

For Claude Code:

```sh
claude mcp add schemagate -e SCHEMAGATE_DATABASE_URL="postgresql+psycopg://<user>:<password>@<host>:5433/yugabyte" -- uvx schemagate-mcp
```

The assistant can then pick the tables for a question and run one read-only query against YugabyteDB.

## What's next

For details on using schemagate, refer to the [schemagate documentation](https://github.com/ashishsinha1602/schemagate).

YugabyteDB includes sample databases for you to explore. Refer to [Sample datasets](/stable/develop/sample-data/).
