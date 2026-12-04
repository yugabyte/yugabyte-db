---
title: Troubleshoot universe issues
headerTitle: Troubleshoot universe issues
linkTitle: Universe issues
description: Troubleshoot universe issues
aliases:
  - /troubleshoot/enterprise-edition/universes/
  - /stable/troubleshoot/enterprise-edition/universes/
menu:
  stable_yugabyte-platform:
    identifier: universe-issues
    parent: troubleshoot-yp
    weight: 20
type: docs
rightNav:
  hideH3: true
  hideH4: true
---

YugabyteDB Anywhere (YBA) allows you to monitor and troubleshoot issues that arise from universes.

## Use metrics

Monitor performance metrics for your universe to ensure the universe configuration matches its performance requirements using the universe **Metrics** page.

The **Metrics** page displays graphs representing information on operations, latency, and other parameters accumulated over time. By examining specific metrics, you can diagnose and troubleshoot issues.

You access metrics by navigating to **Universes > Universe-Name > Metrics**.

For information on the available metrics, refer to [Performance metrics](../../alerts-monitoring/anywhere-metrics/).

## Use nodes status

You can check the status of the YB-Master and YB-TServer on each YugabyteDB node by navigating to **Universes > Universe-Name > Nodes**, as per the following illustration:

![Node Status](/images/yp/troubleshoot-node-status.png)

If issues arise, additional information about each master and YB-TServer is available on their respective **Details** pages, or by accessing `<node_IP>:7000` for YB-Master servers and `<node_IP>:9000` for YB-TServers (unless the configuration of your on-premises data center or cloud-provider account prevents the access, in which case you may consult [Check YugabyteDB servers](/stable/troubleshoot/nodes/check-processes/)).

## Check host resources on the nodes

To check host resources on your YugabyteDB nodes, run the following script, replacing the IP addresses with the IP addresses of your YugabyteDB nodes:

```sh
for IP in 10.1.13.150 10.1.13.151 10.1.13.152; \
do echo $IP; \
  ssh $IP \
    'echo -n "CPUs: ";cat /proc/cpuinfo | grep processor | wc -l; \
      echo -n "Mem: ";free -h | grep Mem | tr -s " " | cut -d" " -f 2; \
      echo -n "Disk: "; df -h / | grep -v Filesystem'; \
done
```

The output should look similar to the following:

```output
10.1.12.103
CPUs: 72
Mem: 251G
Disk: /dev/sda2       160G   13G  148G   8% /
10.1.12.104
CPUs: 88
Mem: 251G
Disk: /dev/sda2       208G   22G  187G  11% /
10.1.12.105
CPUs: 88
Mem: 251G
Disk: /dev/sda2       208G  5.1G  203G   3% /
```

## Troubleshoot universe creation

You typically create universes by navigating to **Universes > Create universe > Primary cluster**, as per the following illustration:

![Troubleshoot universe](/images/yb-platform/troubleshoot-uni-creation.png)

If you disable **Assign Public IP** during the universe creation, the process may fail under certain conditions, unless you either install the following packages on the machine image or make them available on an accessible package repository:

- `chrony`, if you enabled **Use Time Sync** for the selected cloud provider.
- `python-minimal`, if YugabyteDB Anywhere is installed on Ubuntu 18.04.
- `python-setuptools`, if YugabyteDB Anywhere is installed on Ubuntu 18.04.
- `python-six` or `python2-six` (the Python2 version of Six).
- `policycoreutils-python`, if YugabyteDB Anywhere is installed on Oracle Linux 8.
- `selinux-policy` must be on an accessible package repository, if YugabyteDB Anywhere is installed on Oracle Linux 8.
- `locales`, if YugabyteDB Anywhere is installed on Ubuntu.

The preceding package requirements are applicable to YugabyteDB Anywhere v2.13.1.0.

If you are using YugabyteDB Anywhere v2.12 and disable **Use Time Sync** during the universe creation, you also need to install the `ntpd` package.

## Use support bundles

A support bundle collects logs, configuration, and diagnostics from a universe and from YugabyteDB Anywhere into a single archive that you can analyze locally or share with {{% support-platform %}}. For more information, see [Support bundles](../support-bundles/).

## Collect node data

YugabyteDB Anywhere exposes REST APIs that run a short script on universe nodes to collect specified files or directories into archives you can download. This replaces manually SSHing into each node to run the same diagnostic command or gather the same paths.

This feature is only available only via the YugabyteDB Anywhere [REST API](../../anywhere-automation/anywhere-api/) or [CLI](../../anywhere-automation/anywhere-cli/).

### Best practices

- For routine diagnostics that do not require arbitrary commands, consider using [support bundles](../support-bundles/) first.

- These APIs can read arbitrary files and run arbitrary commands on database nodes. They are intended for YugabyteDB Support and site reliability engineers during active troubleshooting. Before using them on a production universe, contact {{% support-platform %}} to confirm the approach and the safest way to invoke the APIs.

- Keep the feature [enabled](#prerequisites) only for the duration of an active troubleshooting session, and set it back to false when you are done.

- Scripts should be short-lived, idempotent, and self-terminating. They run as the configured Linux user on each node; treat them as high-impact commands that can run concurrently on every targeted node. After execution has started on a node, it **cannot** be cancelled remotely from YBA. When you only need logs or configuration files, prefer the file-collection APIs over ad-hoc shell scripts (run-script) so size and depth limits apply and the operation stays auditable.

- Use this feature only for _ad-hoc troubleshooting_. Do not embed it in automation, cron jobs, backup pipelines, or other recurring workflows.

### Prerequisites

The All Nodes Script APIs are disabled by default. All `run-script` and `file-collection` API calls return HTTP 400 until the feature is enabled.

To enable All Nodes Script APIs, set the **Enable All Nodes Script APIs** Universe Runtime Configuration option (config key `yb.node_script.enabled`) to true. Refer to [Manage runtime configuration settings](../../administer-yugabyte-platform/manage-runtime-config/).

In addition, you need the following:

- An [API token](../../anywhere-automation/#authentication) for a user whose role includes the **TROUBLESHOOT** permission on the target universe, and the **DEBUG** permission to download file collections. For information on mapping roles and permissions to API access, see [Manage access to YugabyteDB Anywhere](../../administer-yugabyte-platform/anywhere-rbac/).
- Shell access to the YugabyteDB Anywhere host for any operation that changes state on database nodes (run-script, creating or deleting a file collection, or downloading a collection with cleanup (see [Limitations](#limitations))).

### Using the APIs

The `run-script`, `file-collection create` and `delete` operations, and the "cleanup after download" variant of the `download` operation are restricted to localhost access only; you can only invoke them from the YugabyteDB Anywhere host itself, and not from a remote client.

Per-request limits (timeouts, maximum parallel nodes, maximum file and total collection sizes, maximum directory depth, Linux user, and similar options) are defined in the YugabyteDB Anywhere OpenAPI specification for the `runScript` and `createFileCollection` operations. For details, see the [YugabyteDB Anywhere REST API](../../anywhere-automation/anywhere-api/) documentation.

Avoid long-running or non-idempotent scripts; remote cancellation is not available after a script starts on a node.

Invocations are recorded in the YBA audit log (target type **Universe**; actions include **RunScript**, **CreateFileCollection**, **DownloadFileCollection**, and **DeleteFileCollection**).

The implementation uses the existing Node Agent channel to database nodes; you do not need separate SSH credentials for these APIs when Node Agent is already in use.

#### Run a script on YugabyteDB nodes

Use the `run-script` API when you need the same shell commands executed on many universe nodes in one round trip, instead of SSHing to each host.

Endpoint to run a script:

```sh
POST /api/v2/customers/{cUUID}/universes/{uniUUID}/run-script
```

You can provide the script body or point to a script file that already exists on the YBA host. You can target all nodes, Masters only, TServers only, a specific cluster, or an explicit list of node names, and you can also cap parallel execution across nodes.

The response is synchronous and includes the stdout, exit code, and per-node success or failure summary.

#### Collect files, download, and clean up

- Endpoint to create a collection:

    ```sh
    POST /api/v2/customers/{cUUID}/universes/{uniUUID}/file-collections
    ```

    Accepts a list of file paths and/or directory paths to gather, along with size and depth limits. Files are packaged into a tar archive on each node. The response includes a `collection_uuid` that identifies the collection.

- Endpoint to download a collection:

    ```sh
    GET /api/v2/customers/{cUUID}/universes/{uniUUID}/file-collections/{collectionUUID}/download
    ```

    Streams the per-node archives as a combined download.

- Endpoint to delete a collection:

    ```sh
    DELETE /api/v2/customers/{cUUID}/universes/{uniUUID}/file-collections/{collectionUUID}
    ```

    Removes staged archives from the database nodes and can optionally remove related data from YBA local storage.

Contact {{% support-platform %}} for invocation examples suited to your environment and issue.

## Debug crashing YugabyteDB pods in Kubernetes

If the YugabyteDB pods of your universe are crashing, you can debug them with the help of following instructions.

### Collect core dumps in Kubernetes environments

When dealing with Kubernetes-based installations of YugabyteDB Anywhere, you might need to retrieve core dump files in case of a crash in the Kubernetes pod. For more information, see [Specify ulimit and remember the location of core dumps](../../prepare/server-nodes-software/software-kubernetes/#specify-ulimit-and-remember-the-location-of-core-dumps).

The process of collecting core dumps depends on the value of the sysctl `kernel.core_pattern`, which you can inspect in a Kubernetes pod or node by executing the following command:

```sh
cat /proc/sys/kernel/core_pattern
```

The value of `core_pattern` can be a literal path or it can contain a pipe symbol:

- If the value of `core_pattern` is a literal path of the form `/var/tmp/core.%p`, cores are copied by the YugabyteDB node to a persistent volume directory that you can inspect using the following command:

  ```sh
  kubectl exec -it -n <namespace> <pod_name> -c yb-cleanup -- ls -lht /var/yugabyte/cores
  ```

  In the preceding command, the `yb-cleanup` container of the node is used because the primary YB-Master or YB-TServer container may be in a crash loop.

  To copy a specific core dump file at this location, use the following kubectl `cp` command:

  ```sh
  kubectl cp -n <namespace> -c yb-cleanup <yb_pod_name>:/var/yugabyte/cores/core.2334 /tmp/core.2334
  ```

- If the value of `core_pattern` contains a `|` pipe symbol (for example, `|/usr/share/apport/apport -p%p -s%s -c%c -d%d -P%P -u%u -g%g -- %E`), the core dump is being redirected to a specific collector on the underlying Kubernetes node, with the location depending on the exact collector. In this case, it is your responsibility to identify the location to which these files are written and retrieve them.

### Use debug hooks with YugabyteDB in Kubernetes

You can add your own commands to pre- and post-debug hooks to troubleshoot crashing YB-Master or YB-TServer pods. These commands are run before the database process starts and after the database process terminates or crashes.

For example, to modify the debug hooks of a YB-Master, run following command:

```sh
kubectl edit configmap -n <namespace> ybuni1-asia-south1-a-lbrl-master-hooks
```

This opens the configmap YAML in your editor.

To add multiple commands to the pre-debug hook of `yb-master-0`, you can modify the `yb-master-0-pre_debug_hook.sh` key as follows:

```yaml
apiVersion: v1
kind: ConfigMap
metadata:
  name: ybuni1-asia-south1-a-lbrl-master-hooks
data:
  yb-master-0-post_debug_hook.sh: 'echo ''hello-from-post'' '
  yb-master-0-pre_debug_hook.sh: |
    echo "Running the pre hook"
    du -sh /mnt/disk0/yb-data/
    sleep 5m
    # other commands here…
  yb-master-1-post_debug_hook.sh: 'echo ''hello-from-post'' '
  yb-master-1-pre_debug_hook.sh: 'echo ''hello-from-pre'' '
```

After you save the file, the updated commands will be executed on the next restart of `yb-master-0`.

You can run the following command to check the output of your debug hook:

```sh
kubectl logs -n <namespace> ybuni1-asia-south1-a-lbrl-yb-master-0 -c yb-master
```

Expect an output similar to the following:

```output
...
2023-03-29 06:40:09,553 [INFO] k8s_parent.py: Executing operation: ybuni1-asia-south1-a-lbrl-yb-master-0_pre_debug_hook filepath: /opt/debug_hooks_config/yb-master-0-pre_debug_hook.sh
2023-03-29 06:45:09,627 [INFO] k8s_parent.py: Output from hook b'Running the pre hook\n44M\t/mnt/disk0/yb-data/\n'
```

## Perform the follower lag check during upgrades

You can use the follower lag check to ensure that the YB-Master and YB-TServer process is caught up to its peers. To find this metric on Prometheus, execute the following:

```sh
max by (instance) (follower_lag_ms{instance='<ip>:<http_port>'})
```

- *ip* represents the YB-Master IP or the YB-TServer IP.
- *http_port* represents the HTTP port on which the YB-Master or YB-TServer is listening. The YB-Master default port is 7000 and the YB-TServer default port is 9000.

The result is the maximum follower lag, in milliseconds, of the most recent Prometheus of the specified YB-Master or YB-TServer process.

Typically, the maximum follower lag of a healthy universe is a few seconds at most. The following reasons may contribute to a significant increase in the follower lag, potentially reaching several minutes:

- Node issues, such as network problems between nodes, an unhealthy state of nodes, or inability of the node's YB-Master or YB-TServer process to properly serve requests. The lag usually persists until the issue is resolved.
- Issues during a rolling upgrade, when the YB-Master or YB-TServer process is stopped, upgrade on the associated process is performed, then the process is restarted. During the downtime, writes to the database continue to occur, but the associated YB-Master or YB-TServer are left behind. The lag gradually decreases after the YB-Master or YB-TServer has restarted and can serve requests again. However, if an upgrade is performed on a universe that is not in a healthy state to begin with (for example, a node is down or is experiencing an unexpected problem), a failure is likely to occur due to the follower lag threshold not being reached in the specified timeframe after the processes have restarted. Note that the default value for the follower lag threshold is 1 minute and the overall time allocated for the process to catch up is 15 minutes. To remedy the situation, perform the following:
  - Bring the node back to a healthy state by stopping and restarting the node, or removing it and adding a new one.
  - Ensure that the YB-Master and YB-TServer processes are running correctly on the node.

## Run pre-checks before edit and upgrade operations

YugabyteDB Anywhere runs automated pre-checks before rolling upgrades and other cluster changes begin. The goal is to detect unhealthy nodes, unreachable management paths, or broken inter-node networking early, so rolling software upgrades and edit-cluster operations fail fast instead of stalling mid-task.

Many edit and upgrade dialogs include a **Run Pre-check Only** button. Use this to validate the planned change without applying it. The task appears in the universe **Tasks** list with a **Validation** prefix.

When a pre-check fails, the parent task is blocked in the pre-check phase. Task details and logs show which check failed and on which node. To view results, navigate to your universe **Tasks** tab, or refer to [Monitor and manage universe tasks](../../manage-deployments/retry-failed-task/).

### When pre-checks apply

Pre-checks are run as follows:

- Rolling upgrades. This includes software upgrades, rollbacks, certificate rotation, VM image upgrades, GFlag changes, and other upgrade tasks that use rolling upgrade mode. If `skipNodeChecks` is `true` on the upgrade request, the checks are skipped.

- Edit cluster and universe operations on live nodes. This includes **Edit Universe**, **Replace Node**, and **Decommission Node**.

- Universe creation and node provisioning, including inter-node DB port connectivity checks when new nodes are added.

Pre-checks run on the live subset of nodes in the planned change (nodes that are Live in the task parameters).

Pre-checks do not apply in the following cases:

- Comprehensive pre-checks (service liveness, command execution, DB port connectivity) do not apply to Kubernetes universes.
- Rolling-operation pre-checks (under-replicated tablets, nodes safe to take down, comprehensive pre-checks) do not apply to non-rolling upgrades.
- Nodes not in **Live** state. For rolling upgrades, if any node in the restart set is not Live, comprehensive pre-checks are skipped.
- Task retries. Comprehensive pre-checks run only on the first attempt of a task; retries skip them to avoid duplicate work.

### Configure pre-checks

Most checks can be turned off or tuned using universe-scoped runtime configuration. Use these only when you understand the risk. For example, during a controlled maintenance window with manual validation.

The following universe-scoped runtime configuration parameters control comprehensive pre-checks:

| Flag | Details |
| :--- | :--- |
| `yb.checks.comprehensive_prechecks.enabled` | Default: `true`. When `false`, skips service liveness, command execution, and DB port connectivity checks that are gated on this flag. |
| `yb.checks.comprehensive_prechecks.check_service_liveness_timeout` | Default: `1m`. Timeout for each liveness check subtask during comprehensive pre-checks. |

Refer to [Manage runtime configuration settings](../../administer-yugabyte-platform/manage-runtime-config/) for instructions on viewing and changing these parameters.

### Pre-checks

#### (Rolling operations) Under-replicated tablets

<details>
  <br>

During upgrades, YBA will not proceed if any tablets have fewer than the desired copies of tablets (typically the same as the overall [replication factor (RF)](../../../architecture/key-concepts/#replication-factor-rf)).

**Symptom (approximate sample error message)**

```text
CheckUnderReplicatedTablets, timing out after retrying 20 times for a duration of 10005ms,
greater than max time out of 10000ms. Under-replicated tablet size: 3. Failing....
```

**Possible action/workaround**

1. Fix the root cause of under-replication if it is due to certain YB-TServers being down.
1. Increase the timeout that YBA waits for under-replication to clear by increasing the value for the [global runtime configuration](../../administer-yugabyte-platform/manage-runtime-config/) flag `yb.checks.under_replicated_tablets.timeout`.
1. If temporary unavailability during the upgrade is acceptable, disable this check briefly by turning off the global runtime configuration flag `yb.checks.under_replicated_tablets.enabled` for the universe.

</details>

#### (Rolling operations) Are nodes safe to take down?

<details>
  <br>

During upgrades, YBA will not proceed if any tablets or YB-Masters have fewer than the desired copies of tablets (typically the same as the overall [replication factor (RF)](../../../architecture/key-concepts/#replication-factor-rf)).

**Symptom (approximate sample error message)**

```text
Nodes are not safe to take down:
TSERVERS: [10.1.1.1] have a problem: Server[YB Master - 10.1.1.1:7100] ILLEGAL_STATE[code 9]: 3 tablet(s) would be under-replicated.
Example: tablet c8bf6d0092004dee91c1df80e9f4223a would be under-replicated by 1 replicas
```

**Possible action/workaround**

1. Fix the root cause of under-replication if it is due to certain YB-Masters or YB-TServers being down.
1. Increase the timeout that YBA waits for under-replication to clear by increasing the value for the [global runtime configuration](../../administer-yugabyte-platform/manage-runtime-config/) flag `yb.checks.nodes_safe_to_take_down.timeout`.
1. Allow for YB-TServers to lag more than the default compared to their peers to be considered healthy by changing the global runtime configuration flag `yb.checks.follower_lag.max_threshold`.
1. If temporary unavailability during the rolling operation is acceptable, disable this check briefly by turning off the global runtime configuration flag `yb.checks.nodes_safe_to_take_down.enabled` for the universe.
1. To run the same check manually (for example, to verify specific nodes before starting a rolling operation), use the yb-admin command [are_nodes_safe_to_take_down](../../../admin/yb-admin/#are-nodes-safe-to-take-down).

</details>

#### Leaderless tablets detected on the universe

<details>
  <br>

YBA verifies that the universe is in a healthy state before starting operations. If any tablets do not have leaders, this check prevents further progress.

**Symptom (approximate sample error message)**

```text
There are leaderless tablets: [b8a3e62d6868490abca0aba82e3477d7]
```

**Possible action/workaround**

1. Fix the root cause of certain tablets having no leaders. You may need to contact {{% support-platform %}}.
1. If the situation is temporary, you can raise the timeout for this check using the [global runtime configuration](../../administer-yugabyte-platform/manage-runtime-config/) flag `yb.checks.leaderless_tablets.timeout`.
1. If the universe is in an unhealthy state and you are comfortable with the risk, turn off the check using the global runtime configuration flag `yb.checks.leaderless_tablets.enabled`.

</details>

#### Universe consistency check

<details>
  <br>

YBA verifies that the configuration of deployed YB-Masters and YB-TServers matches the YBA metadata (`universe_details_json`). In general, any discrepancy may indicate that some operations were performed on the YB-Masters/YB-TServers without YBA's knowledge and may need to be reconciled with the YBA metadata. This could happen due to:

- [High availability](../../administer-yugabyte-platform/high-availability/) (HA) was broken; in this case you would have two independent deployments of YBA, one of which could be stale because it was a standby and the last time it was restored was when it was promoted.
- Restoring a stale backup to a standby in HA.
- Manually restoring a stale backup using YBA Installer.
- During manual migration to a new host using YBA Installer.

**Symptom (approximate sample error message)**

```text
No rows updated performing consistency check, stale universe metadata.
```

**Possible action/workaround**

1. If you have a HA setup, check that you are running the task from the correct YBA.
1. Fix the root cause of the inconsistency. You may need to contact {{% support-platform %}}.
1. If the inconsistency was verified to be harmless, you can turn off the check using the [global runtime configuration](../../administer-yugabyte-platform/manage-runtime-config/) flag `yb.universe.consistency_check_enabled`. Exercise caution before proceeding with such an inconsistency as it can have serious consequences.

</details>

#### Cluster consistency check

<details>
  <br>

YBA verifies that the configuration of deployed YB-Masters and YB-TServers matches the YBA metadata (`universe_details_json`). In general, any discrepancy may indicate that some operations were performed on the YB-Masters/YB-TServers without YBA's knowledge and may need to be reconciled with the YBA metadata.

**Symptom (approximate sample error message)**

```text
Unexpected TSERVER: 10.1.1.1, node with such ip is not present in cluster
Unexpected MASTER:, 10.1.1.1 node yb-node-1 is not marked as MASTER
```

**Possible action/workaround**

1. Fix the root cause of the inconsistency. You may need to contact {{% support-platform %}}.
1. If the inconsistency was verified to be harmless, you can turn off the check using the [global runtime configuration](../../administer-yugabyte-platform/manage-runtime-config/) flag `yb.task.verify_cluster_state`. Exercise caution before proceeding with such an inconsistency as it can have serious consequences.

</details>

#### Follower lag check

<details>
  <br>

After a node is restarted as part of a rolling operation, YBA verifies that the YB-Masters and YB-TServers catch up to their peers. If this does not happen in a specified duration, YBA aborts the rolling operation.

**Symptom (approximate sample error message)**

```text
CheckFollowerLag, timing out after retrying 10 times for a duration of 10000ms
```

**Possible action/workaround**

1. Fix any unhealthy nodes in the cluster or problematic network conditions that prevent the node from catching up to its peers.
1. Allow a restarted node more time to catch up to its peers by increasing the timeout for the [global runtime configuration](../../administer-yugabyte-platform/manage-runtime-config/) flag `yb.checks.follower_lag.timeout`.
1. If temporary unavailability is acceptable, disable this check briefly by turning off the global runtime configuration flag `yb.checks.follower_lag.enabled`.

</details>

#### Service liveness check

<details>
  <br>

Confirms YugabyteDB processes (and node agent, if present) respond on each node before YugabyteDB Anywhere restarts or reconfigures them.

**Symptom (approximate sample error message)**

```text
Service(s) MASTER, TSERVER are not alive on node n1 (IP: 10.0.0.5)
```

**Scope:** YB-Master, YB-TServer, and node agent (when installed) on each node in the pre-check set.

**Typical failure conditions**

- YB-Master or YB-TServer process is down or not listening.
- Node agent is registered but not reachable.
- Liveness probe exceeds the configured timeout.

**Possible action/workaround**

1. On the node (or via the YugabyteDB Anywhere UI), verify `yb-master`, `yb-tserver`, and node-agent services are running.
1. Review the universe **Nodes** tab and node logs; fix crash loops or port conflicts.
1. Retry the operation after processes are healthy.

**Disable**

Set `yb.checks.comprehensive_prechecks.enabled` to `false` on the universe.

</details>

#### Node command execution check

<details>
  <br>

Verifies YugabyteDB Anywhere can run remote commands on the node via node agent (preferred) or SSH, before relying on that path for upgrade or edit scripts.

**Symptom (approximate sample error message)**

```text
Cannot execute commands on node n1 (IP: 10.0.0.5). Node may be unreachable or SSH/node-agent connection may be unavailable.
```

**Scope:** Each live node in edit, replace, or decommission operations; each node in the rolling restart set for upgrades; and stop-node when comprehensive pre-checks are enabled.

**Typical failure conditions**

- Dead node.
- Node agent unreachable or not executing commands.
- SSH keys, bastion, or firewall blocking management access.
- Command times out (default **10 seconds** per node).

**Possible action/workaround**

1. Confirm node agent health on the node (`node-agent` service) and that the node appears correctly in YugabyteDB Anywhere.
1. If using SSH fallback, verify provider credentials, security groups, and SSH access from YugabyteDB Anywhere to the node.
1. Fix networking or reinstall node agent if needed. Refer to [Prepare to upgrade YugabyteDB Anywhere](../../upgrade/prepare-to-upgrade/#node-agent).

**Disable**

Set `yb.checks.comprehensive_prechecks.enabled` to `false` on the universe.

</details>

#### DB node port connectivity check

<details>
  <br>

Validates TCP connectivity between database nodes on YB-Master RPC and YB-TServer RPC ports using a socket probe run from one node toward others. Checks both forward (source → target) and reverse (target → source) directions when IPs are available.

**Symptom (approximate sample error message)**

```text
Port connectivity check failed (forward) from n1 (10.0.0.5) to n2 (10.0.0.6) on port 7100
```

**Scope:** Universe create, add node, and related provisioning or configure flows for nodes in eligible states, grouped by availability zone. Runs during universe creation and when adding or configuring nodes. It is not invoked by rolling upgrades or by edit-cluster operations on existing live nodes.

**Typical failure conditions**

- Security groups or firewall rules block RPC ports between availability zones or regions.
- Wrong private or public IP selection for cloud networking.
- Port filtered or unreachable (probe returns UNREACHABLE or FILTERED).

**Possible action/workaround**

1. Ensure the YB-Master and YB-TServer RPC ports (defaults: `7100` and `9100`; configurable per universe) are open between all database nodes in the universe, in both directions.
1. Confirm cloud private IP versus public IP settings match your network design.

**Disable**

Set `yb.checks.comprehensive_prechecks.enabled` to `false` on the universe. The same flag gates this check during provisioning.


</details>

#### Data directory disk space check

<details>
  <br>

Ensures each targeted node has enough free space on the YugabyteDB data directory before running an operation that may write additional state to disk.

**Symptom (approximate sample error message)**

```text
Node n1 has insufficient free disk space on data dir /mnt/d0: required 3221225472 bytes, available 1073741824 bytes
```

**Scope:** Runs as a pre-check for tasks that schedule it. Currently, this applies to the GFlags upgrade task.

**Typical failure conditions**

- Data directory filesystem nearly full.
- Wrong data directory path on the node.

**Possible action/workaround**

1. Free disk space on the data volume or expand the disk.
1. Confirm `data_dir` and mount layout match universe configuration.
1. Retry the task that triggered the pre-check.

**Disable**

For upgrade tasks, set `skipNodeChecks: true` on the upgrade API request.

</details>

#### Duplicate instance check

<details>
  <br>

Queries the cloud provider for each node and fails if more than one VM or instance matches the node's name (and `node-uuid` tag, when present). This guards against orphaned cloud resources left behind by interrupted tasks or manual changes.

**Symptom (approximate sample error message)**

```text
Duplicate instances found for node myuniverse-n1 in universe <uuid>: [{id=i-abc123, private_ip=10.0.0.5, ...}, {id=i-def456, private_ip=10.0.0.9, ...}]
```

**Scope:** Public cloud providers (AWS, GCP, Azure) only; on-prem nodes are skipped. Runs for every node during edit-universe operations when comprehensive pre-checks are enabled.

**Typical failure conditions**

- A prior create, replace-node, or edit task provisioned a VM but did not terminate the old one.
- A stopped or orphaned VM shares the same `Name` tag (AWS) or instance name as the live node.
- Older universes without `node-uuid` tags, where multiple VMs match on name alone.

**Possible action/workaround**

1. In the cloud console, find instances matching the node name from the error (on AWS, search by the `Name` tag).
1. Compare `private_ip` values against the universe **Nodes** tab to identify the orphan.
1. Terminate or delete the extra instance, then retry the operation.

**Disable**

Set `yb.checks.comprehensive_prechecks.enabled` to `false` on the universe.

</details>
