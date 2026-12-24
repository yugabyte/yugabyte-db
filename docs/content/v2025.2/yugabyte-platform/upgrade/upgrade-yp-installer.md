---
title: Upgrade YugabyteDB Anywhere using YBA Installer
headerTitle: Upgrade YugabyteDB Anywhere
linkTitle: Upgrade installation
description: Use YBA Installer to upgrade YugabyteDB Anywhere
menu:
  v2025.2_yugabyte-platform:
    identifier: upgrade-yp-1-installer
    parent: upgrade
    weight: 80
type: docs
---

<ul class="nav nav-tabs-alt nav-tabs-yb">

  <li>
    <a href="../upgrade-yp-installer/" class="nav-link active">
      <i class="fa-solid fa-building"></i>YBA Installer</a>
  </li>

  <li>
    <a href="../upgrade-yp-kubernetes/" class="nav-link">
      <i class="fa-regular fa-dharmachakra" aria-hidden="true"></i>Kubernetes</a>
  </li>

</ul>

If your YugabyteDB Anywhere installation was installed using [YBA Installer](../../install-yugabyte-platform/install-software/installer/), use YBA Installer to upgrade to a newer version. Note that you can only upgrade to a newer version; downgrades are not supported.

For more information, refer to [Compatibility with YugabyteDB](/stable/releases/yba-releases/#compatibility-with-yugabytedb).

## Before you begin

Review the requirements for your upgrade:

- If you are upgrading a YugabyteDB Anywhere installation with high availability enabled, follow the instructions provided in [Upgrade instances](../../administer-yugabyte-platform/high-availability/#upgrade-instances).

- If you are running YugabyteDB Anywhere on a [deprecated OS](../../../reference/configuration/operating-systems/), you need to update your OS before you can upgrade YugabyteDB Anywhere to the next major release.

- YugabyteDB Anywhere (v2025.2.2.0 and later) requires Python v3.10 to v3.12.

  If you are running YugabyteDB Anywhere on a system with Python earlier than 3.10, you will need to update Python on your system before you can upgrade YugabyteDB Anywhere to v2025.1 or later.

- YugabyteDB Anywhere v2025.2 and later require all non-Kubernetes universes have node agent running on their nodes.

- cron-based universes are no longer supported in YugabyteDB Anywhere v2025.2 and later.

- Starting with v2025.2.9.0, the PostgreSQL database bundled with YugabyteDB Anywhere is upgraded from version 14 to version 18. YBA Installer performs the upgrade automatically using the standard PostgreSQL major version upgrade (`pg_upgrade`), and no action is required.

- On x86_64 hosts, review [TA-PLAT-24496](/stable/releases/techadvisories/ta-plat-24496/) and, if necessary, apply the workaround before you upgrade. Without it, YugabyteDB Anywhere operations can fail with `RDSEED persistently failed to produce entropy` errors.

For more information, refer to [Prepare to upgrade](../prepare-to-upgrade/).

## Upgrade using YBA Installer

To upgrade using YBA Installer, first download the version of YBA Installer corresponding to the version of YugabyteDB Anywhere you want to upgrade to.

Download and extract the YBA Installer by entering the following commands:

```sh
wget https://downloads.yugabyte.com/releases/{{<yb-version version="v2025.2" format="long">}}/yba_installer_full-{{<yb-version version="v2025.2" format="build">}}-linux-x86_64.tar.gz
tar -xf yba_installer_full-{{<yb-version version="v2025.2" format="build">}}-linux-x86_64.tar.gz
cd yba_installer_full-{{<yb-version version="v2025.2" format="build">}}/
```

When ready to upgrade, run the `upgrade` command from the untarred directory of the target version of the YugabyteDB Anywhere upgrade:

```sh
sudo ./yba-ctl upgrade
```

YBA Installer runs a pre-check to verify your universes are all running node agent, and none are cron-based. If the pre-check fails, fix the issues before attempting again. Refer to [Prepare to upgrade](../prepare-to-upgrade/) for instructions. (To run only the upgrade pre-check, use the `sudo ./yba-ctl preflight --upgrade` command.)

If the pre-check succeeds, the upgrade takes a few minutes to complete.

When finished, use the status command to verify that YugabyteDB Anywhere has been upgraded to the target version:

```sh
sudo yba-ctl status
```

If you encounter errors or have any problems with an upgrade, contact {{% support-platform %}}.

For more information about using YBA Installer, refer to [Install YugabyteDB Anywhere](../../install-yugabyte-platform/install-software/installer/).
