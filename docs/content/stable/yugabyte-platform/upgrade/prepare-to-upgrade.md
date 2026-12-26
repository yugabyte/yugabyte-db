---
title: Prepare to upgrade YugabyteDB Anywhere
headerTitle: Prepare to upgrade YugabyteDB Anywhere
linkTitle: Prepare to upgrade
description: Review changes that may affect installation
menu:
  stable_yugabyte-platform:
    identifier: prepare-to-upgrade
    parent: upgrade
    weight: 50
type: docs
---

For information on which versions of YugabyteDB are compatible with your version of YugabyteDB Anywhere, see [YugabyteDB Anywhere releases](/stable/releases/yba-releases/).

For information on upgrading universes, refer to [Upgrade the YugabyteDB software](../../manage-deployments/upgrade-software/).

## Upgrading YugabyteDB Anywhere to v2025.2

YugabyteDB Anywhere v2025.2 has the following prerequisites that, if not satisfied, will prevent you from upgrading:

- cron-based universes are not supported. You must first update any cron-based universes to systemd. See [Cron-based universes](#cron-based-universes).

- Universes must be running node agent. See [Node agent](#node-agent).

## Upgrading YugabyteDB Anywhere to v2026.1.3.3

When you upgrade YugabyteDB Anywhere to v2026.1.3.3, do the following:

- Before you upgrade on x86_64 hosts, review [TA-PLAT-24496](/stable/releases/techadvisories/ta-plat-24496/) and, if necessary, apply the RDSEED workaround.
- After you upgrade, update the OTel Collector and node_exporter on the nodes of your VM universes. See [Update OTel Collector and node_exporter after upgrade](../upgrade-yp-otel-node-exporter/).

## High availability

If you are upgrading a YugabyteDB Anywhere installation with high availability enabled, follow the instructions provided in [Upgrade instances](../../administer-yugabyte-platform/high-availability/#upgrade-instances).

## Operating system

If you are running YugabyteDB Anywhere on a [deprecated OS](../../../reference/configuration/operating-systems/), you need to update your OS before you can upgrade YugabyteDB Anywhere to the next major release.

## Python for YugabyteDB Anywhere

YugabyteDB Anywhere v2026.1 and later requires Python v3.10-3.13. If you are running YugabyteDB Anywhere on a system with Python earlier than 3.10, you will need to update Python on your system before you can upgrade YugabyteDB Anywhere to v2026.1 or later. (Note that this requirement applies only to the node running YugabyteDB Anywhere.)

In addition, both python and python3 must symbolically link to Python 3. Refer to [Prerequisites to deploy YBA on a VM](../../prepare/server-yba/).

## Kubernetes installations

Starting in YugabyteDB Anywhere v2026.1.2, YugabyteDB Anywhere Docker images are STIG-compliant and hardened, and run as a non-root user by default.

If your non-OpenShift Kubernetes installation does not pin a user in `securityContext`, upgrading to v2026.1.2 or later migrates the YugabyteDB Anywhere pods to a non-root user.

To keep running as root on a non-OpenShift installation, set `securityContext.runAsUser` to `0` in your Helm values before you upgrade. See [Run containers as non-root](../../install-yugabyte-platform/install-software/kubernetes/#run-containers-as-non-root).

This does not apply to OpenShift. OpenShift always runs containers as non-root and enforces that policy itself, not through `securityContext`.

## cron-based universes

cron and root-level systemd have been deprecated in favor of user-level systemd with node agent for management of universe nodes.

In particular, cron-based universes are not supported in YugabyteDB Anywhere v2025.2 and later.

To update your universes to use systemd:

- If you are running YugabyteDB Anywhere v2024.2.2 or later, navigate to **Universe>Actions>Upgrade to Systemd**.

- If you are running YugabyteDB Anywhere v2024.2.1 or earlier, upgrade YugabyteDB Anywhere to the latest version in the {{<release "2024.2">}} series, then navigate to **Universe>Actions>Upgrade to Systemd**.

## Node provisioning

On-premises nodes are prepared in one of two ways, depending on the access you grant YugabyteDB Anywhere:

- **Non-privileged.** You run `node-agent-provision.sh` on the VM. YugabyteDB Anywhere has no SSH credentials. Refer to [Automatic provisioning without privileged access](../../prepare/server-nodes-software/software-on-prem/).
- **Privileged.** You give YugabyteDB Anywhere an SSH user with passwordless sudo, and it provisions the node when you add the instance. This was formerly called legacy automatic provisioning. Refer to [Automatic provisioning with privileged access](../../prepare/server-nodes-software/software-on-prem-auto/).

Universes already using either method keep working. You can upgrade YugabyteDB Anywhere without moving them.

Nodes you prepared by hand, with no SSH access for YugabyteDB Anywhere and without the script, also keep working. Prepare a new node on that universe the same way the existing nodes were prepared. Mixing hand-prepared and script-provisioned nodes in one universe is discouraged. See [Prepare nodes yourself](../../prepare/server-nodes-software/software-on-prem-manual/) and [Adding a script-provisioned node to a legacy universe](../../prepare/server-nodes-software/software-on-prem/#adding-a-script-provisioned-node-to-a-legacy-universe).

To move a hand-prepared universe onto the provisioning script, re-provision every node with [Re-provision nodes of an existing universe](../../prepare/server-nodes-software/software-on-prem/#re-provision-nodes-of-an-existing-universe-non-sudo-on-premises). Moving is optional. A privileged universe stays on privileged access.

For more information, refer to [On-premises provisioning](../../prepare/server-nodes-software/software-on-prem-legacy/).

### Transparent hugepages

As of May 2025 (and affecting all customers on all versions), there is updated guidance for Transparent Hugepages (THP). THP should be enabled on nodes for optimal performance.

The required settings are described in [Transparent hugepages](../../prepare/server-nodes-software/#transparent-hugepages). Verify that all your DB nodes are configured in Linux with these settings.

Future versions of YugabyteDB Anywhere will flag universes with nodes that do not have these THP settings as mis-configured and/or unhealthy.

What action you take will depend on the type of provider used to create a universe, as described in the following table.

| Provider | Action |
| :--- | :--- |
| AWS, Google, Azure, OCI | Minimal user action needed.<br><br>For new universes, YBA automatically configures nodes with the correct THP settings.<br><br>For existing universes that lack THP or have THP mis-configured, [reprovision the nodes](../../manage-deployments/reprovision-nodes/) (v2026.1.2.0 and later), or run any universe task that causes node re-provisioning (for example, [upgrading Linux](../../manage-deployments/upgrade-nodes-csp/) to apply security patches). |
| On-premises | Some user action is needed.<br><br>New nodes prepared with [privileged access](../../prepare/server-nodes-software/software-on-prem-auto/) or the [non-privileged provisioning script](../../prepare/server-nodes-software/software-on-prem/) get the correct THP settings.<br><br>For an existing privileged universe that lacks THP or has THP misconfigured, [reprovision the nodes](../../manage-deployments/reprovision-nodes/) (v2026.1.2.0 and later). Before v2026.1.2.0, follow the boot disk replacement procedure in [Patch and upgrade the Linux operating system](../../manage-deployments/upgrade-nodes/). THP settings are applied when the node is provisioned again in step 3.<br><br>For an existing non-privileged universe, or for nodes you prepared by hand, re-run [node-agent-provision.sh](../../prepare/server-nodes-software/software-on-prem/#re-provision-nodes-of-an-existing-universe-non-sudo-on-premises). **Reprovision Universe Nodes** is unavailable when YugabyteDB Anywhere has no passwordless sudo. |

## Node agent

YugabyteDB Anywhere v2025.2 and later require universes have node agent running on their nodes. Before you can upgrade to v2025.2 or later, all your universes must be using node agent. (Note that this does not apply to universes deployed on Kubernetes.)

If any universe nodes require an update to node agent, YugabyteDB Anywhere displays a banner on the **Dashboard** to that effect.

You can manually update a universe to node agent by navigating to the universe and clicking **Actions > More > Install Node Agent**.

If you want YugabyteDB Anywhere to automatically update universes requiring node agent, on the banner, click **Automatically Install Node Agents**. YugabyteDB Anywhere will then attempt to update universe nodes to use node agent in the background. If it is unable to update a universe, click **View Node Agents** on the banner to display the **Node Agents** list, where you can identify problem nodes. Make sure the universe nodes satisfy the [prerequisites](../../prepare/server-nodes-software/) and re-try the install by clicking **Actions>Reinstall Node Agent** for the node in the **Node Agents** list.

<details> <summary>Additional settings</summary>

You can configure automatic node agent installation using the following [Runtime Configuration options](../../administer-yugabyte-platform/manage-runtime-config/).

- `yb.node_agent.enabler.run_installer`: Turn automatic node agent installation on or off. Global parameter.
- `yb.node_agent.enabler.reinstall_cooldown`: If installation fails on a node, YugabyteDB Anywhere tries again after this period expires (default is 24 hours).

Note that only a Super Admin user can modify Global configuration settings.

If you previously set the `yb.node_agent.client.enabled` runtime configuration to false for any provider (to prevent automatic node agent installation), you must remove that override (reset it to the default) before you can upgrade.

</details>

## Backup storage

S3 storage _requires_ certificate validation in v2025.2 and later. In addition, you can no longer disable certificate validation using the Server certificate verification for S3 backup/restore (`yb.certVerifyBackupRestore.is_enforced`) Global Runtime Configuration option.

If you are using S3 storage with custom self-signed or CA certificates, do the following _before you upgrade_:

- Add the certificates to the YugabyteDB Anywhere Trust Store. Refer to [Add certificates to your trust store](../../security/enable-encryption-in-transit/trust-store/).
- If you previously disabled certificate validation using the `yb.certVerifyBackupRestore.is_enforced` runtime configuration, re-enable it (set it to 'true'). Refer to [Manage runtime configuration settings](../../administer-yugabyte-platform/manage-runtime-config/).

## LDAP bind passwords

In v2026.2 and later, YugabyteDB Anywhere redacts LDAP bind passwords in API responses by default. Before you upgrade, update any automation that reads universe details from the API and sends them back, such as the YugabyteDB Anywhere Terraform provider or custom API clients, so that it handles `REDACTED` values. Refer to [Redact LDAP bind passwords in API responses](../../security/authentication/ldap-authentication-platform/#before-you-upgrade).

## xCluster DR

Manual schema change mode is deprecated.

For universes running v2024.2 to v2025.2.0, Semi-automatic mode is recommended.

For universes running v2025.2.1 and later, Automatic mode is recommended, and Semi-automatic mode is deprecated.

When possible, you should delete existing Manual or Semi-automatic DR configurations (as appropriate) and re-create them using Semi-automatic or Automatic mode to reduce the operational burden of DDL changes. You can do this any time after upgrading. Refer to [Schema change modes](../../back-up-restore-universes/disaster-recovery/#schema-change-modes).
