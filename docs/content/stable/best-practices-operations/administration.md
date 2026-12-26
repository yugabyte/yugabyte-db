---
title: Best practices for YSQL database administrators
headerTitle: Best practices for YSQL database administrators
linkTitle: YSQL database administrators
description: Tips and tricks to build YSQL applications
headcontent: Tips and tricks for administering YSQL databases
menu:
  stable:
    identifier: best-practices-ysql-administration
    parent: best-practices-operations
    weight: 10
aliases:
  - /stable/develop/best-practices/administration/
type: docs
---

Database administrators can fine-tune YugabyteDB deployments for better reliability, performance, and operational efficiency by following targeted best practices. This guide outlines key recommendations for configuring single-AZ environments, optimizing memory use, accelerating CI/CD tests, and safely managing concurrent DML and DDL operations. These tips are designed to help DBAs maintain stable, scalable YSQL clusters in real-world and test scenarios alike.

## Single availability zone (AZ) deployments

In single AZ deployments, you need to set the [yb-tserver](../../reference/configuration/yb-tserver) flag `--durable_wal_write=true` to not lose data if the whole data center goes down (for example, power failure).

## Allow for tablet replica overheads

Although you can manually provision the amount of memory each TServer uses using flags ([--memory_limit_hard_bytes](../../reference/configuration/yb-tserver/#memory-limit-hard-bytes) or [--default_memory_limit_to_ram_ratio](../../reference/configuration/yb-tserver/#default-memory-limit-to-ram-ratio)), this can be tricky as you need to take into account how much memory the kernel needs, along with the PostgreSQL processes and any Master process that is going to be colocated with the TServer.

{{<note title = "Kubernetes deployments">}}
For Kubernetes universes, memory limits are controlled via resource specifications in the Helm chart. Accordingly, `--default_memory_limit_to_ram_ratio` does not apply, and `--memory_limit_hard_bytes` is automatically set from the Kubernetes pod memory limits.

See [Memory limits in Kubernetes deployments](../../deploy/kubernetes/single-zone/oss/helm-chart/#memory-limits-for-kubernetes-deployments) for details.
{{</note>}}

Accordingly, you should use the [--use_memory_defaults_optimized_for_ysql](../../reference/configuration/yb-tserver/#use-memory-defaults-optimized-for-ysql) flag, which gives good memory division settings for using YSQL, optimized for your node's size.

If this flag is true, then the [memory division flag defaults](../../reference/configuration/yb-tserver/#memory-division-flags) change to provide much more memory for PostgreSQL; furthermore, they optimize for the node size.

Note that although the default setting is false, when creating a new universe using yugabyted or YugabyteDB Anywhere, the flag is set to true, unless you explicitly set it to false.

For more details, refer to [Memory and tablet limits](../../deploy/checklist/#memory-and-tablet-limits).

## Settings for CI and CD integration tests

You can set certain flags to increase performance using YugabyteDB in CI and CD automated test scenarios as follows:

- Point the flags `--fs_data_dirs`, and `--fs_wal_dirs` to a RAMDisk directory to make DML, DDL, cluster creation, and cluster deletion faster, ensuring that data is not written to disk.
- Set the flag `--yb_num_shards_per_tserver=1`. Reducing the number of shards lowers overhead when creating or dropping YSQL tables, and writing or reading small amounts of data.
- Use colocated databases in YSQL. Colocation lowers overhead when creating or dropping YSQL tables, and writing or reading small amounts of data.
- Set the flag `--replication_factor=1` for test scenarios, as keeping the data three way replicated (default) is not necessary. Reducing that to 1 reduces space usage and increases performance.
- Use `TRUNCATE table1,table2,table3..tablen;` instead of CREATE TABLE, and DROP TABLE between test cases.

## Concurrent DML during a DDL operation

DDL statements take table-level locks, as in PostgreSQL. A DDL such as `ALTER TABLE <table> ... ADD COLUMN` waits for open transactions that are using the table, and statements on that table that arrive later wait for the DDL to finish. A long-running transaction can therefore hold up a schema change and everything queued behind it.

To keep schema changes from disrupting applications:

- Set `lock_timeout` in the session that runs the schema change, and retry if it times out.
- Before you start, look for long-running and idle-in-transaction sessions.

For details, see [DML and DDL](../../explore/transactions/ddl-concurrency/#dml-and-ddl). Versions before v2026.2 behave differently; see [Differences from earlier versions](../../explore/transactions/ddl-concurrency/#differences-from-earlier-versions).

## Concurrent DDL during a DDL operation

Run DDL statements in the same database sequentially, for example from a single migration job. YugabyteDB runs them one at a time even when they change unrelated tables, so running them in parallel gains no time, and a long-running DDL such as a large `CREATE INDEX` delays the DDL behind it.

You can run DDL statements in different databases concurrently. The exception is DDL on objects shared by all databases, such as roles and tablespaces: two sessions that change the same shared object at the same time can conflict, so run these sequentially.

For details, see [DDL and DDL](../../explore/transactions/ddl-concurrency/#ddl-and-ddl).

## Preload PostgreSQL system catalog entries into the local catalog cache

Many common PostgreSQL operations, such as parsing a query, planning, and so on, require looking up entries in PostgreSQL system catalog tables, including pg_class, pg_operator, pg_statistic, and pg_attribute, for PostgreSQL metadata for the columns, operators, and more.

Each PostgreSQL backend (process) caches such metadata for performance reasons. In YugabyteDB, misses on these caches need to be loaded from the YB-Master leader. As a result, initial queries on that backend can be slow until these caches are warm, especially if the YB-Master leader is in a different region.

You can customize this tradeoff to control the preloading entries into PostgreSQL caches. Refer to [Customize preloading of YSQL catalog caches](../ysql-catalog-cache-tuning-guide/) for information on how to make the right tradeoffs for your application.
