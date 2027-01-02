---
title: Upgrade universes with a new version of YugabyteDB
headerTitle: Upgrade a universe
linkTitle: Upgrade a universe
description: Use YugabyteDB Anywhere to upgrade the YugabyteDB software on universes.
headcontent: Upgrade the YugabyteDB software on your universe
menu:
  stable_yugabyte-platform:
    identifier: upgrade-software-install
    parent: upgrade-software
    weight: 20
type: docs
---

YugabyteDB is a distributed database that can be installed on multiple nodes. Upgrades happen in-place with minimal impact on availability and performance. This is achieved using a rolling upgrade, where each node is upgraded one at a time. YugabyteDB [automatically rebalances](../../../architecture/docdb-sharding/cluster-balancing/) the universe as nodes are taken down and brought back up during the upgrade.

If you have issues after upgrading a universe, you can roll back in-place and restore the universe to its state before the upgrade.
<!-- Roll back is available for universes being upgraded from YugabyteDB version 2.20.3 and later. -->

You upgrade a universe in the following phases:

- Upgrade - Update the nodes in the universe to the new database version.
- Monitor - Evaluate the performance and functioning of the new version.
- Rollback - If you encounter any issues while monitoring the universe, you have the option to roll back in-place and restore the universe to its state before the upgrade.
<!-- (Roll back is available for universes being upgraded from YugabyteDB version 2.20.3 and later.) -->
- Finalize - Depending on the changes included in the upgrade, you may need to finalize the upgrade to make the upgrade permanent. The system will tell you if this step is necessary. After finalizing, you can no longer roll back.

{{<tags/feature/ea idea="486">}}Optionally, you can perform a [canary upgrade](#canary-upgrade). A canary upgrade is a standard rolling upgrade with optional pauses so you can monitor the cluster and choose to resume or roll back before continuing.

For more information on upgrading universes, refer to [Upgrade FAQ](/stable/faq/operations-faq/#upgrade).

## Perform the upgrade

{{< warning title="For YugabyteDB upgrades in YugabyteDB Anywhere" >}}
You can only upgrade from a stable version to another stable version, or from a preview version to another preview version. Optionally, you can set a runtime flag `yb.skip_version_checks`, to skip all YugabyteDB version checks during upgrades. For more information, contact {{% support-platform %}}.
{{< /warning >}}

You perform a rolling upgrade on a live universe deployment as follows:

1. Navigate to **Universes** and select your universe.

1. Click **Actions > Upgrade Database Version** to display the **Upgrade Database** dialog.

    ![Upgrade Database](/images/yb-platform/upgrade/upgrade-database.png)

1. Choose the target version you want to upgrade to.

    {{< note title="Downgrading" >}}
Currently, you cannot downgrade a universe to an older YugabyteDB release. For assistance with downgrades, contact Yugabyte Support.
    {{< /note >}}

    If you choose a target version where you will need to finalize the upgrade, YugabyteDB Anywhere displays a message to that effect.

1. Choose the **Rolling Upgrade** option.

    Select rolling upgrade to minimize application disruption (at the expense of a longer node-by-node iterative operation). Deselect this option if application downtime is not a concern, and you favor speed; the database cluster is taken offline to perform the upgrade.

1. If you are performing a rolling upgrade and your universe supports [batched rolling restart](../edit-config-flags/#batched-rolling-restart), specify the maximum number of nodes to process per batch.

1. If you are performing a rolling upgrade, specify the delay between node upgrades.

    The delay allows the newly restarted node to stabilize before proceeding to the next node. For example, it may take some time for the overall query performance to return to the baseline as leader roles move away and back to this node because read caches take time to warm up. The delay value implies the minimal amount of time allocated for all the operations with the node including, stop and start. This is a heuristic that varies according to the workload profile of the application hitting the database.

    For a database with very little activity, it's typically safe to set this duration to as low as 0 seconds (for example, the cluster is new and has little data, no leaders getting re-elected, and no database smart clients needing updates to cluster membership).

    For a database with a lot of data and activity, you may want to increase the 180 second default, to wait for tablet load-balancing to stabilize before proceeding to the next node.

1. Click **Upgrade**.

YugabyteDB Anywhere starts the upgrade process, and you can view the progress on the **Tasks** tab.

### Upgrade manually-provisioned on-premises universe

If you are upgrading a manually-provisioned [On-Premises](../../configure-yugabyte-platform/on-premises/) universe from a database version prior to 2.18.0 to a version at 2.18.0 or later, you must additionally manually install YB Controller (YBC) after the otherwise-automated software upgrade procedure completes.

To install YBC, call the following API after the software upgrade:

```sh
curl --location --request PUT '<YBA-url>/api/v1/customers/<customerID>/universes/<UniverseID>/ybc/install' \
     --header 'X-AUTH-YW-API-TOKEN: <YBA-api-auth-token>'
```

To view your Customer ID and API Token, click the **Profile** icon in the top right corner of the YugabyteDB Anywhere window.

You can view your Universe ID from your YugabyteDB Anywhere universe URL, as follows:

```sh
https://<YB-Anywhere-IP-address>/universes/<universe-ID>
```

## Monitor the universe

Once all the nodes have been upgraded, monitor the universe to ensure it is healthy:

- Make sure workloads are running as expected and there are no errors in the logs.
- Check that all nodes are up and reachable.
- Check the [performance metrics](../../alerts-monitoring/anywhere-metrics/) for spikes or anomalies.

If you have problems, you can [roll back](#roll-back-an-upgrade) during this time.

For upgrades that require finalizing, you can monitor for as long as you need, up to a _maximum recommended limit of two days_ to avoid operator errors that can arise from having to maintain two versions.

A subset of features that require format changes will not be available until the upgrade is finalized. 

{{< warning title="DDLs remain blocked until the upgrade is finalized" >}}
If you are performing a [YSQL major upgrade](../ysql-major-upgrade-yba/), DDL statements and other catalog modifications continue to be blocked during the monitoring phase, including for validation or test queries. A blocked DDL returns the following:

```output
ERROR: YSQL DDLs, and catalog modifications are not allowed during a major YSQL upgrade
```

This is expected. DDL support resumes after you finalize or roll back the upgrade. Refer to [Limitations](../ysql-major-upgrade-yba/#limitations) for the full list of operations unavailable until then.
{{< /warning >}}

You cannot perform another upgrade until you have finalized the current one.

If you are satisfied with the upgrade:

- For upgrades that do not require finalizing, the upgrade is effectively complete.

- For upgrades that require finalizing, proceed to [Finalize](#finalize-an-upgrade) the upgrade.

## Roll back an upgrade

If you aren't satisfied with an upgrade, you can roll back to the version that was previously installed.

{{< note title="Operator-managed universes" >}}
You can't roll back an upgrade on a universe that the [YugabyteDB Kubernetes Operator](../../anywhere-automation/yb-kubernetes-operator/) manages. To change an operator-managed universe, update its custom resource instead. (In v2026.2.0, **Roll Back Upgrade** is still shown for these universes, but the rollback fails with a 403 error.)
{{< /note >}}

To roll back an upgrade, do the following:

1. Navigate to **Universes** and select your universe.

1. Click **Actions > Roll Back Upgrade** to display the **Roll Back Upgrade** dialog.

    ![Roll back upgrade](/images/yb-platform/upgrade/upgrade-rollback.png)

1. Choose the **Roll back one node at a time** option and set the delay between nodes restarting.

    Select this option to minimize application disruption (at the expense of a longer node-by-node iterative operation). Deselect this option if application downtime is not a concern, and you favor speed; the database cluster is taken offline to perform the upgrade.

1. If you are rolling back one node at a time, specify the delay between node upgrades.

1. Click **Proceed With Rollback**.

YugabyteDB Anywhere starts the rollback process, and you can view the progress on the **Tasks** tab.

## Finalize an upgrade

If your upgrade requires finalizing, the universe has a status of Pending upgrade finalization.

![Finalize upgrade](/images/yb-platform/upgrade/upgrade-finalize.png)

You have the option of [rolling back](#roll-back-an-upgrade), or finalizing. Note that you can't roll back after you finalize.

To finalize an upgrade, do the following:

1. Navigate to **Universes** and select your universe.

1. Click **Finalize Upgrade**.

1. Click **Proceed to finalize the upgrade** to confirm.

## Canary upgrade

{{<tags/feature/ea idea="486">}}A canary upgrade is a standard rolling upgrade with optional pauses so you can monitor the cluster and choose to resume or roll back before continuing.

Canary upgrade is not supported on Kubernetes-based universes.

While in Early Access, canary upgrade is not available by default. To make it available, set the **Enable Canary Upgrade** Universe Runtime Configuration option (config key `yb.upgrade.enable_canary_upgrade`) to true. Refer to [Manage runtime configuration settings](../../administer-yugabyte-platform/manage-runtime-config/).

You perform a canary upgrade on a live universe deployment as follows:

1. Navigate to **Universes** and select your universe.

1. Click **Actions > Upgrade Database Version** to display the **Upgrade Database** dialog.

1. Choose the target version you want to upgrade to.

1. Choose **Canary Upgrade**.

1. Configure your **Upgrade Plan**.

    - Choose the upgrade order for AZs in the universe.
    - Set pause points between zone upgrades.

        The primary cluster is upgraded before the read replica (if present).

        Pausing after the first AZ is upgraded is recommended so that you can evaluate and rollback early if needed.

        Pause after all Masters is also recommended. When set, YugabyteDB Anywhere stops after every Master is upgraded, so you can validate leader health and metadata before TServers are restarted.

1. Configure the **Upgrade Pace**.

    Specify the maximum number of nodes to process per batch and the delay between node upgrades.

1. Click **Upgrade**.

While the upgrade is in progress, a banner is displayed at the top of the window. To monitor progress, click **Open Upgrade Monitor** on the banner to display the **Upgrade Monitor**.

When YugabyteDB Anywhere reaches a pause point, the universe status is _Paused_, and the upgrade task stops until you act.

While paused, you can resume the upgrade, roll back, or destroy the universe. Other actions (such as edit universe, GFlags changes, backups, or finalize) are not available until the upgrade progresses or is rolled back.

At each pause:

1. Review Upgrade Monitor to see completed AZs and the current step.
1. Make sure workloads are running as expected, and there are no errors in the logs.
1. Check that upgraded nodes are up and reachable.
1. Review performance metrics for spikes or anomalies.

If you have problems, in the **Upgrade Monitor**, click **Roll Back**, or click **Actions>Roll Back Upgrade**.

To resume, in the **Upgrade Monitor**, click **Resume Upgrade**. Do not resume a universe you have not validated.

If the upgrade task fails (universe status _Upgrade Failed_, not merely _Paused_), **Retry** the task to start a new upgrade run linked to the failed one. Zones already upgraded during the earlier attempt are preserved and skipped.

If the failure happens in between the upgrade steps reported in the upgrade monitor side panel (that is, universe status reports the failure and there is a failure task banner), review the software upgrade task in the **Task** tab. To roll back the upgrade, go to universe **Actions>Roll Back Upgrade**.

## Upgrades with xCluster and xCluster DR

During the upgrade process, xCluster Disaster Recovery continues to function, with the following caveats:

- Failover is not available while the DR replica is being upgraded.
- Switchover is only available after the upgrade is finalized on both the DR standby and the DR primary. This is due to the requirement that a DR target must always be the same or newer than the DR primary.

Use the following guidance when upgrading universes in [xCluster replication](../xcluster-replication/) or with [xCluster Disaster Recovery](../../back-up-restore-universes/disaster-recovery/) (DR).

### Upgrade xCluster DR and unidirectional xCluster

Upgrade the target (DR replica) before the source (DR primary). After the target universe is upgraded and finalized, you can proceed to upgrade the source universe.

In {{<release "2025.1.2.0">}} or later, YugabyteDB Anywhere automatically disables Point-in-Time Recovery (PITR) schedules associated with transactional xCluster at the start of an upgrade. This lasts until the upgrade is either successfully finalized or rolled back. Replication continues to work.

{{< note title="Note" >}}
xCluster replication requires the target universe version to be the same or later than the source universe version. Setup of a new xCluster replication will fail if this check fails. Existing replications will automatically pause if the source universe is finalized before the target universe.
{{< /note >}}

{{< warning title="TA-31533: Verify before upgrading" >}}
For some xCluster setups, before upgrading, you should run a verification script to check if the universe is affected by TA-31533. For more information, refer to {{<ta 31533>}}.
{{< /warning >}}

To upgrade universes in DR or transactional xCluster, the sequence is as follows:

1. Upgrade the target (DR replica).
1. Validate that reads work on the target.
1. Finalize the upgrade on the target.
1. Upgrade the source (DR primary).
1. Perform validation tests ([Monitor phase](#monitor-phase)).

    Perform any application-level tests as needed (including, if needed, application-level failovers).

1. Finalize the upgrade on the source.

DR failover is available after step 3; DR switchover is available after both universes are finalized.

### Upgrade bidirectional xCluster

If you have bidirectional xCluster replication, perform the upgrade steps for each universe individually and monitor both of them. If you encounter any issues, roll back both universes. If everything appears to be in good condition, finalize both universes with as little delay as possible.

The sequence is as follows:

1. Upgrade B.
1. Upgrade A.
1. Perform validation tests ([Monitor phase](#monitor-phase) for both clusters).

    Perform any application-level tests as needed (including, if needed, application-level failovers).

    Note that any features that rely on [PITR](#backups-and-point-in-time-recovery) are not possible during the monitoring phase.

1. Finalize the upgrade on A, and finalize the upgrade on B. Do these as near simultaneously as possible.

## Learn more

For internal details about the steps involved in a YugabyteDB rolling upgrade, refer to [Upgrade a deployment](../../../manage/upgrade-deployment/).
