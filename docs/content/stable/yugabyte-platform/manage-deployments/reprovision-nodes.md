---
title: Reprovision universe nodes
headerTitle: Reprovision universe nodes
linkTitle: Reprovision nodes
description: Re-run node provisioning on existing universe nodes.
headcontent: Re-apply OS-level settings and reinstall node agent
menu:
  stable_yugabyte-platform:
    identifier: reprovision-nodes
    parent: manage-deployments
    weight: 12
type: docs
---

Starting in YugabyteDB Anywhere v2026.1.2.0, you can re-run node provisioning on an existing universe so OS-level settings match what the current YugabyteDB Anywhere expects.

Your data is preserved. Only the OS and node agent layers are reprovisioned; database software and data volumes remain untouched.

The action applies the following OS settings:

- Process and open-file limits (`nofile`, `nproc`)
- [Transparent hugepages](../../../deploy/manual-deployment/system-config/#enable-transparent-hugepages) (THP)
- Clock synchronization (chrony / ClockBound)
- Kernel/sysctl values (for example, `vm.swappiness`, `vm.max_map_count`, core dump pattern)

## When to reprovision

YugabyteDB Anywhere applies these settings when it provisions a node. These settings can change later if an operator updates a limit or sysctl manually, or if a configuration-management process overwrites a file or stops a service. If a change is incompatible with YugabyteDB, the node is misconfigured even though the database software and data remain unchanged.

Universe health checks report that drift. For example:

- A process-limit or open-file warning, when `nofile` or `nproc` has been lowered.
- A transparent hugepages warning, when THP is disabled or no longer matches the [required settings](../../prepare/server-nodes-software/#transparent-hugepages).
- A clock or NTP warning, when chrony is stopped or the system clock is no longer synchronized.
- A [YNP Version Skew](../../prepare/server-nodes-software/software-on-prem/#keep-provisioning-current) alert, when the node's provisioning version is behind YugabyteDB Anywhere. This check runs when the `yb.node_agent.enable_ynp_version_check` runtime parameter is true.

Reprovisioning writes the current settings back and reinstalls node agent as part of provisioning. You can also run it proactively, before a health check reports a problem. After you upgrade YugabyteDB Anywhere, the OS settings it expects may have changed, and existing nodes can be out of date until you reprovision them.

In YugabyteDB Anywhere v2026.1.2.0 and later, **Actions > More > Reprovision Universe Nodes** is available for supported public cloud and on-premises universes whenever no other universe task is running, just like **Reinstall Node Agent**. Reinstall Node Agent reinstalls node agent. Reprovision Universe Nodes re-applies the OS settings above and reinstalls node agent as part of that provisioning.

Reprovisioning performs a rolling restart, the same as a node resize or VM image upgrade. Perform it during a low-traffic period and avoid scheduled backup windows.

{{< warning title="Replication factor less than 3" >}}
If the universe replication factor is less than 3, the universe is not available for reads and writes while nodes restart.
{{< /warning >}}

## Limitations

This action is not available for Kubernetes universes.

It is available for universes that YugabyteDB Anywhere provisions itself: public cloud, and on-premises universes with passwordless sudo.

| Deployment type | Support |
| :-------------- | :------ |
| Public cloud (AWS, GCP, Azure, OCI) | Full UI and API support. |
| On-premises, privileged (passwordless sudo) | Full UI and API support. YugabyteDB Anywhere signs in and provisions the node. See [Automatic provisioning with privileged access](../../prepare/server-nodes-software/software-on-prem-auto/). |
| On-premises, non-privileged (no passwordless sudo) | Not supported. The UI hides the action. The API returns an error. |

For a non-privileged universe, or for nodes you [prepared by hand](../../prepare/server-nodes-software/software-on-prem-manual/), re-apply OS settings by running [node-agent-provision.sh](../../prepare/server-nodes-software/software-on-prem/#re-provision-nodes-of-an-existing-universe-non-sudo-on-premises).

A node prepared using `node-agent-provision.sh` runs a user-level node agent. When that node belongs to a privileged provider (YugabyteDB Anywhere has passwordless sudo), the UI still shows the action and the API accepts the request. The task then fails its precheck, because YugabyteDB Anywhere provisioning does not manage a user-level node agent. Re-apply OS settings by running `node-agent-provision.sh` on the node.

Reprovisioning leaves the universe on the access model used to create it. It does not move a hand-prepared node onto privileged provisioning, and it does not move node agent between the system systemd and the `yugabyte` user's systemd. Starting in v2026.2.0.0, it does move `node_exporter` to a user-level unit. See [Node exporter](#node-exporter). Moving a hand-prepared universe onto the provisioning script is optional. See [Node provisioning](../../upgrade/prepare-to-upgrade/#node-provisioning).

This action does not replace [patching the Linux OS](../upgrade-nodes/) or replacing a boot disk. After a boot disk replacement, continue to follow that procedure, which reinstalls YugabyteDB software on the node.

## Reprovision nodes

{{< warning title="YugabyteDB Anywhere v2026.1.3.3" >}}
In v2026.1.3.3, reprovisioning fails at the WaitForServer (YB-Master) step unless the server launcher script is installed on each node (PLAT-23460). Before you reprovision, [install the server launcher](../../upgrade/upgrade-yp-otel-node-exporter/#install-the-server-launcher).
{{< /warning >}}

To reprovision nodes, do the following:

1. Navigate to your universe.

1. Click **Actions > More > Reprovision Universe Nodes**.

1. Choose which nodes to reprovision:

    - **All nodes in this Universe** reprovisions every node, one at a time.
    - **Selected node** targets a single node. This option is unavailable for single-node universes.

1. Click **Reprovision Universe Nodes**.

YugabyteDB Anywhere starts a **ProvisionUniverseNodes** task. For each node, it does the following:

- Verifies the node is safe to take down.
- Stops YB-Master, YB-TServer, and YB Controller processes.
- Re-applies the OS settings listed above and reinstalls node agent.
- Starts the processes again, and waits for the server to be ready.

The task is rolling, [abortable, and retryable](../retry-failed-task/).

## Node exporter

Starting in v2026.2.0.0, reprovisioning moves node_exporter from the root-level systemd unit to a user-level unit of the `yugabyte` user. When node-to-node encryption is on, the universe switches node_exporter to HTTPS at the end of a run that uses **All nodes in this Universe** (or an API call with an empty `nodeNames`). A **Selected node** run moves that node's unit but doesn't switch the universe, even for the last root-level node. To switch after moving nodes one at a time, run **All nodes in this Universe**, or turn node-to-node encryption off and on. This action fails its precheck on a node that runs a user-level node agent. Re-run [`node-agent-provision.sh`](../../prepare/server-nodes-software/software-on-prem/#re-provision-nodes-of-an-existing-universe-non-sudo-on-premises) on that node instead.

The task still stops YB-Master, YB-TServer, and YB Controller on each node, including when you run it to move node_exporter. For a replication factor less than 3, the universe is unavailable for reads and writes while a node restarts. Refer to [Node exporter](../../security/enable-encryption-in-transit/#node-exporter).

## Use the API

To reprovision all nodes:

```sh
curl '<platform-url>/api/v1/customers/<customer_uuid>/universes/<universe_uuid>/upgrade/provision_nodes' -X 'POST' -H 'X-AUTH-YW-API-TOKEN: <api-token>' -H 'Content-Type: application/json' -H 'Accept: application/json, text/plain, */*' \
--data-raw '{"nodeNames":[]}'
```

An empty `nodeNames` array means all nodes in the universe. To target a single node, pass that node's name:

```sh
curl '<platform-url>/api/v1/customers/<customer_uuid>/universes/<universe_uuid>/upgrade/provision_nodes' -X 'POST' -H 'X-AUTH-YW-API-TOKEN: <api-token>' -H 'Content-Type: application/json' -H 'Accept: application/json, text/plain, */*' \
--data-raw '{"nodeNames":["<node_name>"]}'
```

For information on creating an API token, refer to [API authentication](../../anywhere-automation/#authentication).
