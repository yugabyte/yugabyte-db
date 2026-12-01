---
title: Use YugabyteDB Anywhere to monitor tasks
headerTitle: Monitor and manage universe tasks
linkTitle: Monitor universe tasks
description: Use YugabyteDB Anywhere to monitor universe tasks
headcontent: Monitor task details and manage tasks for YugabyteDB Anywhere universes
menu:
  stable_yugabyte-platform:
    identifier: retry-task
    parent: manage-deployments
    weight: 75
rightNav:
  hideH4: true
type: docs
---

You can view the status and details of tasks performed on your YugabyteDB Anywhere universes, including create universe, edit universe, software upgrades, flag changes, and more using the universe **Tasks** page. You can also manage these tasks by retrying failed ones, rolling back failed ones that are still safe to undo (v2026.2 and later), or aborting those still in progress.

To view the task history for all your universes, navigate to **Tasks**; to view the tasks for a specific universe, navigate to **Universes > Universe-Name > Tasks**, as shown in the following illustration:

![Task history](/images/yp/task-history.png)

For a detailed task view, navigate to the **Tasks** page, and click the task you want to inspect. The detailed task view provides a granular breakdown of how the task executed. From this view, you can:

- Monitor subtask progress: Check the status and progress of the individual subtasks.
- Access Yugaware Logs: Click **Yugaware Log**. This takes you directly to the relevant logs page for in-depth troubleshooting.
- Retry failed tasks: Click **Retry**.
- Roll back failed tasks: Click **Rollback** or **Roll Back**. Available in v2026.2 and later, and only while the change is still safe to undo.
- Abort in progress tasks: Click **Abort**.

## View what was changed

For certain tasks that modify your universe, you'll find dedicated buttons in the detailed view that show you the exact changes:

- Software upgrade: Click **View Software Upgrade Changes** to see a breakdown of the modifications introduced by the upgrade, including both original and new values.

- Edit universe: Click **View Universe Changes** to display a granular breakdown of the modifications made during the universe edit.

- GFlags upgrade: Click **View GFlags Changes** to review the specific GFlags that were altered, showing both their previous and updated values.

## Manage tasks

From the detailed task view, you can also manage tasks that are running or failed, including aborting an in-progress operation, retrying a failed task, or rolling back a failed task that supports it.

### Abort a running task

If a task is currently running and supports interruption, you can abort it:

1. From the **Tasks** page, click the task to display its details, or click **View Details** in the progress bar for the running task you want to abort.

1. From the detailed task view, click **Abort**.

### Retry a failed task

In case of most task failures in YugabyteDB Anywhere universes (VMs or Kubernetes), you can retry the tasks from YugabyteDB Anywhere or via an [equivalent API](https://api-docs.yugabyte.com/docs/yugabyte-platform/68aaf7829e04f-retry-a-universe-task).

To retry a failed task, do one of the following:

- Navigate to your universe, and click **Retry task** as per the following illustration:

    ![Retry task](/images/yp/retry-task1.png)

- From the **Tasks** page, click the task to display its details, and click **Retry**.

A retry of the original task reruns the individual steps of the task in an idempotent fashion. This should resolve a failure if it was caused by a temporary issue.

For example, a quota limit may prevent a universe scale up task, causing it to fail. When the quota limit is adjusted to the right value and the task is retried, it should succeed. If the underlying issue is more permanent, contact {{% support-platform %}}.

Critical task failures, such as scaling a universe, placement changes, software upgrades, and flag changes block other critical tasks from being run on the universe. It is recommended to retry the failed task to completion before attempting other operations on the universe, or contact {{% support-platform %}} if the task continues to fail.

Note that some operations, such as taking [universe backups](../../back-up-restore-universes/) or creating [support bundles](../../troubleshoot/universe-issues/#use-support-bundles), can always be attempted even after such failures.

#### When to avoid retrying

For some failures, a retry of the task might continue to fail indefinitely. For example, an incorrect flag value might have been specified during a flag update operation. In such cases, run a new flag update operation with the corrected flag value instead of retrying the failed operation. You can fix the operation parameters instead of retrying for the following operations:

- [Flag updates](../../scale-deployments/edit-config-flags/)
- [Upgrade Linux Version](../upgrade-nodes/)
- [Update Kubernetes overrides](../../scale-deployments/edit-helm-overrides/)
- [Changing the instance configuration](../../scale-deployments/edit-universe/#vertical-scaling) of a Kubernetes universe

### Roll back a failed task

In YugabyteDB Anywhere v2026.2 and later, you can roll back some failed tasks to the universe state from before the task made a change. YugabyteDB Anywhere shows **Rollback** only while that change is still safe to undo. After the task passes that point, or if it failed during [pre-checks](../../troubleshoot/universe-issues/#run-pre-checks-before-edit-and-upgrade-operations) before any change was recorded, **Rollback** is not shown. Retry the task, or contact {{% support-platform %}}.

To roll back a failed task, do one of the following:

- On the universe, click **Rollback Task**.
- On a failed edit universe, click **Roll Back** on the universe banner.
- On the **Tasks** page, open the task and click **Rollback**.

Confirm the rollback. YugabyteDB Anywhere starts a new task that undoes the failed change. If that rollback task fails, retry it. For a failed edit universe, the banner offers **Retry Rollback** and **Retry Universe Update**. No other operation can run on the universe until one of those succeeds.

An edit universe rollback does not change database servers that are already in use. It removes resources the failed edit created and had not put into use, and restores the universe configuration from before the edit.

#### Which tasks can be rolled back

| Task | What rollback does | When rollback is not offered |
| :--- | :--- | :--- |
| [Edit universe](../../scale-deployments/edit-universe/) (VMs or Kubernetes) | Restores the configuration from before the edit, and removes nodes the edit added that are not yet in use. | The edit turns [dedicated masters](../../create-deployments/dedicated-master/) on or off. The task failed in pre-checks. Disabled when `yb.task.allow_edit_universe_rollback` is false. |
| Add a node (VMs) | Removes the node being added, before it joins the cluster. | The node has started a YB-TServer, or has joined the YB-Master quorum. Not available on Kubernetes. Disabled when `yb.task.allow_add_node_rollback` is false. |
| [Resize a node](../../scale-deployments/edit-universe/#vertical-scaling) (VMs) | Restores the previous instance type, disk IOPS, and disk throughput. | Disk size is not reduced. Not available for a Kubernetes disk resize. Reverting IOPS or throughput is refused while the cloud provider still rejects a reverse disk modification; retry the rollback after that window. Disabled when `yb.task.allow_resize_node_rollback` is false. |
| Create a read replica (VMs or Kubernetes) | Deletes the read replica the failed create added, including a replica that was only partly created. | The read replica is no longer on the universe. |

These three flags are global runtime configuration and default to true. Only a Super Admin can change a global runtime configuration option. Refer to [Manage runtime configuration settings](../../administer-yugabyte-platform/manage-runtime-config/).

A failed [software upgrade](../upgrade-software-install/#roll-back-an-upgrade) uses **Actions > Roll Back Upgrade**, not **Rollback Task**. A failed [disaster recovery switchover](../../back-up-restore-universes/disaster-recovery/) can be rolled back from the task while the previous replication stream still exists. If that stream is gone, retry the switchover.

YugabyteDB Anywhere can also roll back some failed edit universe tasks on its own, when the edit was only adding nodes and none of those nodes were created. This is off by default. To turn it on, set the global runtime configuration flag `yb.task.enable_edit_auto_rollback` to true.

## Pre-checks

A task that fails in [pre-checks](../../troubleshoot/universe-issues/#run-pre-checks-before-edit-and-upgrade-operations) has not changed the universe, so there is nothing to roll back. Fix the failed check and retry, or submit the operation again with corrected settings. Many edit and upgrade pages also include **Run Pre-check Only**, which validates a change without applying it.
