---
title: YugabyteDB Aeon
headerTitle: YugabyteDB Aeon
linkTitle: YugabyteDB Aeon
headcontent: Fully managed YugabyteDB-as-a-Service
aliases:
  - /stable/deploy/yugabyte-cloud/
menu:
  stable_yugabyte-cloud:
    name: "Overview"
    identifier: yugabyte-cloud
    parent: yugabytedb-managed
    weight: 1
type: indexpage
breadcrumbDisable: true
cascade:
  unversioned: true
---

YugabyteDB Aeon is a fully managed YugabyteDB-as-a-Service that allows you to run YugabyteDB clusters on Amazon Web Services (AWS), Microsoft Azure, and Google Cloud Platform (GCP).

{{<tip>}}
YugabyteDB Aeon SLA service availability is [99.99%](https://www.yugabyte.com/yugabytedb-managed-service-level-agreement/#:~:text=a%20minimum%20of-,99.99,-%25%20of%20the%20time). For the current status of the service, see [Status](https://status.yugabyte.cloud/).
{{</tip>}}

{{< sections/2-boxes >}}
  {{< sections/bottom-image-box
    title="Serverless Postgres"
    description="Fully managed PostgreSQL for any workload, from a single application to fleets of databases. One free cluster per organization."
    buttonText="Learn more"
    buttonUrl="serverless/"
    imageAlt="Serverless Postgres" imageUrl="/images/homepage/serverless-postgres.svg"
  >}}

  {{< sections/bottom-image-box
    title="Distributed Postgres"
    description="Deploy single- and multi-region YugabyteDB clusters on Amazon Web Services (AWS), Microsoft Azure, and Google Cloud Platform (GCP)."
    buttonText="Learn more"
    buttonUrl="distributed-postgres/"
    imageAlt="Distributed Postgres" imageUrl="/images/homepage/locally-laptop.svg"
  >}}
{{< /sections/2-boxes >}}

## Choose the right cluster

Use [Serverless Postgres](serverless/) for PostgreSQL applications and fleets of databases, including workloads moving from another managed PostgreSQL service. Each application or tenant gets an isolated PostgreSQL database, and you can fork a zero-copy branch when a test, a migration, or an agent needs its own copy of the data. Serverless Postgres is free to start.

Use [Distributed Postgres](distributed-postgres/) for production applications that must stay available as load grows, or that serve users in more than one region. You choose the fault tolerance and topology, and deploy on Amazon Web Services (AWS), Microsoft Azure, or Google Cloud Platform (GCP). Clusters are billed per vCPU.

| | [Serverless Postgres](serverless/) | [Distributed Postgres](distributed-postgres/) |
| :--- | :--- | :--- |
| Best for | PostgreSQL applications, and fleets of databases with one per application or tenant | Production applications that need high availability, more nodes, or several regions |
| Start | One free cluster per organization, with 1 vCPU and 8 GiB RAM | Billed per vCPU. [Free trial](managed-freetrial/) credits are available |
| Availability | Runs on a shared pool, with resources isolated between tenants | Fault tolerance across nodes, availability zones, or regions |
| Topology | One database per application or tenant. Fork zero-copy branches for separate copies of the data | Single region, replicate across regions, partition by region, and read replicas |
| Scale | Resize the vCPU and memory of an endpoint | Add or remove nodes, or change vCPUs and disk size |
| Network | Public endpoint with trusted IP addresses | VPC peering or a private link, plus IP allow lists |

### How Serverless Postgres works

Serverless Postgres and Distributed Postgres are built on the same resilient YugabyteDB storage foundation. They differ in how PostgreSQL runs on top of it.

In Serverless Postgres, your application connects to standard PostgreSQL. Compute and storage are separate:

- **One writer per database.** Each branch has a single read-write [endpoint](serverless/manage/#manage-endpoints), which runs PostgreSQL. You scale it by resizing its vCPU and memory, not by adding writers.
- **Storage on the YugabyteDB foundation.** The endpoint keeps no data files of its own. Writes go to a write-ahead log service, and a page service stores the pages and serves them back to PostgreSQL. This storage layer replicates data for resilience, and keeps the history that [branches](serverless/manage/) fork from.
- **No distribution to design for.** Because there is one writer, you don't choose shard keys, redesign the schema, or tune queries for a distributed database.

Distributed Postgres runs YSQL, the PostgreSQL-compatible query layer of YugabyteDB, on every node of the cluster. Any node can accept writes, so write throughput grows as you add nodes, and the cluster stays available through node, zone, or region failures. In exchange, you design tables and indexes with data distribution in mind.

Start with Serverless Postgres when a single writer can handle the workload. If an application outgrows one writer, or needs multi-region availability, move it to Distributed Postgres. Both are PostgreSQL-compatible, so your application and its queries carry over. Before you move, review the schema for distribution, such as the choice of [primary keys](/stable/develop/data-modeling/primary-keys-ysql/) and [indexes](/stable/develop/data-modeling/secondary-indexes-ysql/), and test the performance of your critical queries. Also check that the PostgreSQL features your application uses are supported; see [SQL feature support](/stable/api/ysql/sql-feature-support/).

## More resources

{{< sections/3-boxes >}}
  {{< sections/3-box-card
  title="Manage your accounts"
  linkText1="Add users and accounts"
  linkUrl1="managed-security/"
  linkText2="Manage billing"
  linkUrl2="cloud-admin/cloud-billing-profile/"
  linkText3="Automation"
  linkUrl3="managed-automation/"
  >}}

  {{< sections/3-box-card
  title="More Information"
  linkText1="What's new"
  linkUrl1="release-notes/"
  linkText2="Troubleshoot"
  linkUrl2="cloud-troubleshoot/"
  linkText3="FAQ"
  linkUrl3="../faq/yugabytedb-managed-faq/"
  >}}

  {{< sections/3-box-card
  title="Support"
  linkText1="Contact Support"
  linkUrl1="https://support.yugabyte.com/hc/en-us/requests/new?ticket_form_id=360003113431"
  linkTarget1="_blank"
  linkText2="YugabyteDB Aeon Status"
  linkUrl2="https://status.yugabyte.cloud/"
    linkTarget2="_blank"
  linkText3="Join Our Community"
  linkUrl3="https://inviter.co/yugabytedb"
  linkTarget3="_blank"
  >}}
{{< /sections/3-boxes >}}

## Continue learning

{{< sections/3-boxes >}}
  {{< sections/3-box-card
  title="Build Applications"
  description="Start coding in your favorite programming language using these examples."
  buttonText="Get Started"
  buttonUrl="/stable/develop/tutorials/build-apps/"
  >}}

  {{< sections/3-box-card
  title="Yugabyte University"
  linkText1="YugabyteDB Aeon Basics"
  linkUrl1="https://university.yugabyte.com/courses/yugabytedb-managed-basics"
  linkTarget1="_blank"
  linkText2="YSQL Exercises: Basic queries"
  linkUrl2="https://university.yugabyte.com/courses/ysql-exercises-simple-queries"
  linkTarget2="_blank"
  >}}

  {{< sections/3-box-card
  title="YouTube Channel"
  description="Learn how to use YugabyteDB Aeon with this series of short tutorials."
  buttonText="Watch"
  buttonUrl="https://www.youtube.com/playlist?list=PL8Z3vt4qJTkIAYWaUOE_CIntxTHho_pBh"
  buttonTarget="_blank"
  >}}
{{< /sections/3-boxes >}}
