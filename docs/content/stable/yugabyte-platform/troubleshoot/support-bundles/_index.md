---
title: Support bundles in YugabyteDB Anywhere
headerTitle: Support bundles
linkTitle: Support bundles
headcontent: Collect diagnostics to share with Yugabyte Support
description: Collect logs, configuration, and diagnostics from universes and YugabyteDB Anywhere into an archive to share with Yugabyte Support.
menu:
  stable_yugabyte-platform:
    identifier: support-bundles
    parent: troubleshoot-yp
    weight: 25
type: indexpage
---

A support bundle collects logs, configuration, and diagnostics from a universe and from YugabyteDB Anywhere (YBA) into a single archive that you can analyze locally or share with {{% support-platform %}}.

YBA offers two kinds of support bundles, which are created, stored, and listed separately:

- Support bundle v1 collects files from all nodes in a universe. Create v1 bundles using the universe **Support Bundles** dialog, the v1 REST API, or `yba universe support-bundle`.
- {{<tags/feature/ea idea="2607">}} Support bundle v2, available in v2026.2.0.0 and later, adds runtime diagnostics and read-only query output, node selection, size estimates, YBA-only bundles, and CPU and memory limits on database nodes. Create v2 bundles using the YBA UI (after you enable v2), `yba universe support-bundlev2`, or the v2 REST API.

{{<index/block>}}

  {{<index/item
    title="Support bundle v1"
    body="Create support bundles of universe logs and diagnostics."
    href="support-bundle-v1/"
    icon="fa-thin fa-box-archive">}}

  {{<index/item
    title="Support bundle v2"
    body="Collect scoped support bundles with runtime diagnostics and resource limits."
    href="support-bundle-v2/"
    icon="fa-thin fa-boxes-stacked">}}

{{</index/block>}}
