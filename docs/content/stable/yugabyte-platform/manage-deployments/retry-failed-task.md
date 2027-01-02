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
- Roll back failed tasks (v2026.2 and later): **Rollback Task** on the universe, **Roll Back** on a failed edit, or **Rollback** on the task page.
- Abort in progress tasks: Click **Abort**.

## View what was changed

For certain tasks that modify your universe, you'll find dedicated buttons in the detailed view that show you the exact changes:

- Software upgrade: Click **View Software Upgrade Changes** to see a breakdown of the modifications introduced by the upgrade, including both original and new values.

- Edit universe: Click **View Universe Changes** to display a granular breakdown of the modifications made during the universe edit.

- GFlags upgrade: Click **View GFlags Changes** to review the specific GFlags that were altered, showing both their previous and updated values.

## Manage tasks

From the detailed task view, you can also manage tasks that are running or failed, including aborting an in-progress operation, retrying a failed task, or rolling back a failed task.

Roll back when the failure was caused by the requested change itself. For example, an instance type the provider can't supply. Retry when the cause was temporary. For example, a quota limit that has since been raised.

If the failed task was close to finishing, retrying it is usually faster than rolling back.

### Abort a running task

If a task is currently running and supports interruption, you can abort it:

1. From the **Tasks** page, click the task to display its details, or click **View Details** in the progress bar for the running task you want to abort.

1. From the detailed task view, click **Abort**.

### Retry a failed task

In case of most task failures in YugabyteDB Anywhere universes (VMs or Kubernetes), you can retry the tasks from YugabyteDB Anywhere or via an [equivalent API](https://api-docs.yugabyte.com/docs/yugabyte-platform/68aaf7829e04f-retry-a-universe-task).

To retry a failed task, do one of the following:

- Navigate to your universe, and click **Retry task** in the banner.

- From the **Tasks** page, click the task to display its details, and click **Retry**.

A retry of the original task reruns the individual steps of the task in an idempotent fashion. This should resolve a failure if it was caused by a temporary issue.

For example, a quota limit may prevent a universe scale up task, causing it to fail. When the quota limit is adjusted to the right value and the task is retried, it should succeed. If the underlying issue is more permanent, [roll back](#roll-back-a-failed-task).

Critical task failures, such as scaling a universe, placement changes, software upgrades, and flag changes block other critical tasks from being run on the universe. It is recommended to retry the failed task to completion before attempting other operations on the universe, or contact {{% support-platform %}} if the task continues to fail.

Note that some operations, such as taking [universe backups](../../back-up-restore-universes/) or creating [support bundles](../../troubleshoot/universe-issues/#use-support-bundles), can always be attempted even after such failures.

#### When to avoid retrying

For some failures, a retry of the task might continue to fail indefinitely. For example, an incorrect flag value might have been specified during a flag update operation. In such cases, run a new flag update operation with the corrected flag value instead of retrying the failed operation. You can fix the operation parameters instead of retrying for the following operations:

- [Flag updates](../../scale-deployments/edit-config-flags/)
- [Upgrade Linux Version](../upgrade-nodes/)
- [Update Kubernetes overrides](../../scale-deployments/edit-helm-overrides/)
- [Changing the instance configuration](../../scale-deployments/edit-universe/#vertical-scaling) of a Kubernetes universe

### Roll back a failed task

In YugabyteDB Anywhere v2026.2 and later, you can roll back some failed tasks to the universe configuration from before the task made a change. Support for more task types will be added in future releases.

For edit universe, add node, and resize node tasks, when the task first locks the universe for a change, YugabyteDB Anywhere records the universe's configuration before the change and keeps that record with the universe until the task succeeds or is rolled back. Rollback uses this record, so it still works after YugabyteDB Anywhere restarts. Software upgrade rollback uses the previous software version, and disaster recovery switchover rollback uses the previous xCluster configuration.

#### When rollback is available

Rollback is offered for a task when all of the following are true:

- The task failed or was aborted.
- The task [supports rollback](#tasks-that-support-rollback).
- It is still the most recent task to change the universe. If another task, such as a retry or a rollback, starts on the universe, the earlier task can no longer be rolled back.
- It hasn't reached its rollback point. After that point, you can only retry the task.
- For an edit universe task, the edit didn't change whether the universe uses [dedicated master nodes](../../create-deployments/dedicated-master/).
- For an edit universe, create read replica, or software upgrade task, the universe isn't managed by the [YugabyteDB Kubernetes Operator](../../anywhere-automation/yb-kubernetes-operator/). To change an operator-managed universe, update its custom resource instead. (Note that in v2026.2.0, **Roll Back Upgrade** is still shown for an operator-managed universe, but the rollback fails with a 403 error.)

Rollback of edit universe, add node, and resize node tasks is controlled by the global runtime configuration flags `yb.task.allow_edit_universe_rollback`, `yb.task.allow_add_node_rollback`, and `yb.task.allow_resize_node_rollback`. Each defaults to true. Only a Super Admin can change a global runtime configuration option. Refer to [Manage runtime configuration settings](../../administer-yugabyte-platform/manage-runtime-config/).

#### Tasks that support rollback

The following tasks support rollback.

| Failed task | Can be rolled back until |
| :--- | :--- |
| [Edit universe](../../scale-deployments/edit-universe/) (VM) | Masters are moved, new tablet servers start taking data, nodes being removed are blacklisted, or the placement is updated. |
| [Edit universe](../../scale-deployments/edit-universe/) (Kubernetes) | Disks of existing pods are resized, masters are moved, pods in a zone are replaced by a [full move](../../scale-deployments/kubernetes-full-move/), or the placement is updated. |
| Add node (VM) | The node joins the master quorum or its tablet server starts. |
| [Create read replica](../../create-deployments/read-replicas/) (VM and Kubernetes) | The task succeeds. Rollback deletes the read replica. |
| [Resize node](../../scale-deployments/edit-universe/#vertical-scaling) (VM) | The volume size is changed. |
| [Software upgrade](../upgrade-software-install/#roll-back-an-upgrade) (VM and Kubernetes) | The upgrade is finalized. |
| [DR switchover](../../back-up-restore-universes/disaster-recovery/) | The original xCluster configuration is deleted. |

A resize node rollback restores the previous instance type, flags, IOPS, and throughput. It does not reduce the volume size. **Rollback** stays available for an IOPS or throughput change. If the cloud provider's disk-modification cooldown is still active, that rollback fails. Retry it after the cooldown.

To roll back a failed task, do one of the following:

- On the universe, click **Rollback Task**.
- On a failed edit universe, click **Roll Back** on the universe banner.
- On the **Tasks** page, open the task and click **Rollback**.
- For a software upgrade, click **Actions > Roll Back Upgrade**. Refer to [Roll back an upgrade](../upgrade-software-install/#roll-back-an-upgrade).

Confirm the rollback. YugabyteDB Anywhere starts a new task that undoes the failed change. If that rollback task fails, retry it. For a failed edit universe, the banner offers **Retry Rollback** and **Retry Universe Update**. Other critical operations stay blocked until one of those succeeds. [Universe backups](../../back-up-restore-universes/) and [support bundles](../../troubleshoot/universe-issues/#use-support-bundles) can still be attempted.

## Pre-checks

A task that fails in [pre-checks](../../troubleshoot/universe-issues/#run-pre-checks-before-edit-and-upgrade-operations) has not changed the universe, so there is nothing to roll back or retry. Fix the failed check, and then submit the operation again. To validate a change without applying it, click **Run Pre-check Only** where it's available.
