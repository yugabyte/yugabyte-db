---
title: Advanced capabilities
headerTitle: Advanced capabilities
linkTitle: Advanced capabilities
description: Enable and configure YugabyteDB capabilities such as connection pooling, change data capture, colocation, and parallel queries.
headcontent: Enable and configure capabilities that extend your YugabyteDB universe
menu:
  stable:
    identifier: additional-features
    parent: launch-and-manage
    weight: 40
type: indexpage
---

{{<index/block>}}

  {{<index/item
    title="YSQL Connection Manager"
    body="Built-in connection pooling for YSQL."
    href="connection-manager-ysql/"
    icon="fa-thin fa-phone">}}

  {{<index/item
    title="Change Data Capture"
    body="Capture changes made to data in the database."
    href="change-data-capture/"
    icon="fa-thin fa-arrows-rotate">}}

  {{<index/item
    title="Colocation"
    body="Keep closely related data together via colocation."
    href="colocation/"
    icon="fa-thin fa-people-roof">}}

  {{<index/item
    title="Resource Governance for multitenancy"
    body="Isolate CPU usage across databases (tenants)."
    href="multitenancy/"
    icon="fa-thin fa-people-group">}}

  {{<index/item
    title="Parallel queries"
    body="Leverage multiple CPUs to answer queries faster."
    href="parallel-query/"
    icon="fa-thin fa-grip-lines-vertical">}}

  {{<index/item
    title="Follower reads"
    body="Serve reads from a closer replica when staleness is acceptable."
    href="follower-reads/"
    icon="fa-thin fa-clock">}}

  {{<index/item
    title="PostgreSQL extensions"
    body="Use PostgreSQL extensions to extend the functionality of YSQL."
    href="pg-extensions/"
    icon="fa-thin fa-puzzle">}}

  {{<index/item
    title="Auto Analyze service"
    body="Automate execution of ANALYZE commands."
    href="auto-analyze/"
    icon="fa-thin fa-microscope">}}

  {{<index/item
    title="History retention"
    body="Keep the snapshot of a long-running transaction readable."
    href="history-retention/"
    icon="fa-thin fa-clock-rotate-left">}}

{{</index/block>}}
