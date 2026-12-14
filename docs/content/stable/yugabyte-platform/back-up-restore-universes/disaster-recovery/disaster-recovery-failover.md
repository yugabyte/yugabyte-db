---
title: Unplanned failover with disaster recovery
headerTitle: Unplanned failover
linkTitle: Failover
description: Unplanned failover using disaster recovery
headContent: Failover of application traffic to the DR replica
menu:
  stable_yugabyte-platform:
    parent: disaster-recovery
    identifier: disaster-recovery-failover
    weight: 30
type: docs
---

Unplanned failover is the process of switching application traffic to the DR replica universe in case the DR primary universe becomes unavailable. One of the common reasons for such a scenario is an outage of the primary region.

## Perform failover

Use the following procedure to perform an unplanned failover to the DR replica and resume applications.

If the DR primary is terminated for some reason, do the following:

1. Stop the application traffic to ensure no more updates are attempted.

1. Navigate to your DR primary universe **xCluster Disaster Recovery** tab and select the replication configuration.

1. Note the **Potential data loss on failover** to understand the extent of possible data loss as a result of the outage, and determine if the extent of data loss is acceptable for your situation.

    - The potential data loss is computed as the safe time lag that existed at the current safe time on the DR replica.
    - Use the **Tables** tab to understand which specific tables have the highest safe time lag and replication lag.

    For more information on replication metrics, refer to [Replication](../../../../launch-and-manage/monitor-and-alert/metrics/replication/).

1. To proceed, click **Actions** and choose **Failover**.

1. Enter the name of the DR replica and click **Initiate Failover**.

    YugabyteDB Anywhere restores the DR replica databases to a consistent state as of the current safe time, and switches the DR replica universe to be the DR primary.

    By default, YugabyteDB Anywhere uses the PITR snapshot schedules created during DR setup to restore the databases. For DR configurations created without PITR snapshot schedules, YugabyteDB Anywhere takes a snapshot of each database at failover time and restores to the current safe time. In this case, you can't specify a different restore time. Refer to [Failover without PITR snapshot schedules](../#failover-without-pitr-snapshot-schedules).

1. Resume the application traffic on the new DR primary.

At this point, the DR configuration is halted and needs to be repaired.

![Disaster recovery failed](/images/yb-platform/disaster-recovery/disaster-recovery-failed.png)

## Repair DR after failover

There are two options to repair a DR that has failed over:

- If the original DR primary has recovered and is fully functional with no active alerts, you can configure DR to use this universe as a DR replica.
- If the original DR primary cannot be recovered, create a new universe to be configured to act as the DR replica (see [Prerequisites](../disaster-recovery-setup/#prerequisites)).

In both cases, repairing DR involves making a full copy of the databases through the backup-restore process.

To repair DR, do the following:

1. Navigate to your (new) DR primary universe **xCluster Disaster Recovery** tab and select the replication configuration.

1. Click **Repair DR** to display the **Repair DR** dialog.

    ![Repair DR](/images/yb-platform/disaster-recovery/disaster-recovery-repair.png)

1. If the current DR replica (formerly the DR primary) has recovered and is fully functional with no active alerts, choose **Reuse the current DR replica**.

    To use a new universe as the DR replica, choose **Select a new universe as DR replica** and select the universe.

1. Click **Initiate Repair**.

After the repair is complete, if your eventual desired configuration is for the replica (that is, the former primary if you chose Reuse, or the new one you added to DR to act as DR replica) to be the DR primary, follow the steps for [Planned switchover](../disaster-recovery-switchover/).

{{< warning title="Important" >}}
Do not attempt a switchover if you have not first repaired DR.
{{< /warning >}}

### Fix up sequences and serial columns

In v2025.1.1 or earlier, if you are using sequences, you need to manually synchronize the sequence next values on the new DR primary after failover. This ensures that new writes on the new DR primary do not conflict with existing data.

For example, if you have a SERIAL column in a table and the highest value in that column after switchover is 500, you need to set the sequence associated with that column to a value higher than 500, such as 501. This ensures that new writes on new DR primary do not conflict with existing data.

Use the [nextval](../../../../api/ysql/exprs/sequence_functions/func_nextval/) function to set the sequence next values appropriately.
