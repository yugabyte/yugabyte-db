---
title: Serverless Postgres in YugabyteDB Aeon
headerTitle: Serverless Postgres
linkTitle: Serverless Postgres
headContent: Fully managed PostgreSQL, from a single application to fleets of databases
description: Serverless Postgres in YugabyteDB Aeon, fully managed PostgreSQL for any workload.
aliases:
  - /stable/yugabyte-cloud/cloud-basics/create-clusters/create-clusters-free/
  - /stable/yugabyte-cloud/cloud-basics/create-clusters-free/
  - /stable/yugabyte-cloud/free-tier/
menu:
  stable_yugabyte-cloud:
    identifier: aeon-serverless
    parent: yugabytedb-managed
    weight: 24
    params:
      classes: separator
type: indexpage
showRightNav: true
---

Serverless Postgres is a fully managed PostgreSQL service in YugabyteDB Aeon. Use it for any PostgreSQL workload, including applications moving from another managed PostgreSQL service, and fleets of databases with one per application, tenant, or agent. Each gets its own isolated PostgreSQL database.

A Serverless Postgres cluster includes the following features:

- An isolated PostgreSQL database for each application or tenant.
- Zero-copy branching.

Your organization has a single account for serverless clusters, created when you create your first Serverless Postgres cluster.

Serverless Postgres is free to start. The free tier includes one cluster per organization, with 1 AMP vCPU and 8 GiB RAM.

To use larger sizes or more clusters, create a [billing profile](../cloud-admin/cloud-billing-profile/) for the serverless account. Only Admin users can create a billing profile.

{{<index/block>}}

  {{<index/item
    title="Create and connect"
    body="Create a Serverless Postgres cluster and connect to it."
    href="create-connect/"
    icon="fa-thin fa-bolt">}}

  {{<index/item
    title="Manage a cluster"
    body="Add branches, add compute endpoints, and resize compute."
    href="manage/"
    icon="fa-thin fa-sliders">}}

  {{<index/item
    title="Monitor a cluster"
    body="View the cluster summary and performance metrics."
    href="monitor/"
    icon="fa-thin fa-chart-line">}}

  <!-- Hidden until Backups is released.
  {{<index/item
    title="Back up and restore"
    body="Take and schedule snapshots, and restore to a new cluster."
    href="backups/"
    icon="fa-thin fa-clock-rotate-left">}}
  -->

  {{<index/item
    title="AMP MCP Server"
    body="Manage clusters from an AI client such as Claude Code."
    href="mcp-server-amp/"
    icon="fa-thin fa-robot">}}

{{</index/block>}}

## Clusters

To open a cluster, click **Clusters** in the left navigation and select the cluster. The cluster page has the following tabs:

| Tab | Description |
| :--- | :--- |
| Overview | A summary of the cluster, and key metrics. See [Monitor a cluster](monitor/#overview). |
| Branches | The cluster's branches, and the compute endpoints on each branch. See [Manage a cluster](manage/). |
| Monitoring | Performance metrics. See [Monitor a cluster](monitor/#monitoring). |

<!-- Hidden until Backups is released.
| Backups | Snapshots and point-in-time recovery. See [Back up and restore](backups/). |
-->

## Tasks

Creating, resizing, or deleting a resource records a task. To see a task's progress, or the error if it failed, click **Tasks** in the left navigation and open the task.

## Next steps

- [Explore distributed SQL with Distributed Postgres](../distributed-postgres/)
- [Build an application](/stable/develop/tutorials/build-apps/)

Share your feedback, questions, and suggestions with other users on the [YugabyteDB Community Slack]({{<slack-invite>}}).
