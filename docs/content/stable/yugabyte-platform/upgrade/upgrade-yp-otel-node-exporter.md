---
title: Update OTel Collector and node_exporter on universe nodes
headerTitle: Update OTel Collector and node_exporter after upgrade
linkTitle: Update OTel Collector and node_exporter
description: After upgrading YugabyteDB Anywhere to v2026.1.3.3, update the OpenTelemetry Collector and node_exporter on existing universe nodes.
headcontent: Post-upgrade steps for YugabyteDB Anywhere v2026.1.3.3
menu:
  stable_yugabyte-platform:
    identifier: upgrade-yp-otel-node-exporter
    parent: upgrade
    weight: 81
type: docs
---

YugabyteDB Anywhere v2026.1.3.3 ships updated builds of the OpenTelemetry (OTel) Collector (0.165.1) and node_exporter (1.13.1-fips) that address security vulnerabilities (PLAT-24152, PLAT-24053). Upgrading YugabyteDB Anywhere does not replace either binary on the nodes of existing universes. After you upgrade YugabyteDB Anywhere to v2026.1.3.3 or later, perform the following procedures on each universe:

- [Update the OTel Collector](#update-the-otel-collector), if the universe exports metrics, audit logs, or query logs.
- [Update node_exporter](#update-node-exporter).

The procedures are independent; updating one does not update the other. You do not need to upgrade YugabyteDB.

These procedures apply to VM universes (public cloud and on-premises) whose nodes run node agent. Kubernetes universes run the OTel Collector as a sidecar and do not use node_exporter, so they don't need these steps.

## Before you begin

You need `curl` and `jq` on the machine where you run the API commands.

To prepare to run the API commands, do the following once:

1. Get an API token. In YugabyteDB Anywhere, navigate to **User Profile** and click **Generate Key**.

    Generating a key replaces your current token, so scripts that use the old token stop working. For more information, see [YugabyteDB Anywhere API](../../anywhere-automation/anywhere-api/).

1. Set the following variables. The customer UUID is the **Customer ID** shown on **User Profile**.

    ```sh
    YBA=https://<yba-host>
    TOKEN=<api-token>
    CUUID=<customer-uuid>
    ```

1. Verify that YugabyteDB Anywhere is v2026.1.3.3 or later. The version is shown in the page footer (**Platform Version**), or use the API:

    ```sh
    curl -sk -H "X-AUTH-YW-API-TOKEN: $TOKEN" "$YBA/api/v1/app_version"
    ```

Then do the following for each universe:

1. Set the universe UUID (shown in the universe page URL):

    ```sh
    UUUID=<universe-uuid>
    ```

1. Make sure the universe is in a Ready state and no task is running on it.

1. Check which telemetry exports are enabled.

    In the universe, navigate to **Settings > Telemetry Export**, where each card shows **Active** or **Export Off**.

    Or use the API:

    ```sh
    curl -sk -H "X-AUTH-YW-API-TOKEN: $TOKEN" \
      "$YBA/api/v2/customers/$CUUID/universes/$UUUID/export-telemetry-configs" \
      | jq 'with_entries(select(.value != null)) | keys'
    ```

    If the list includes `metrics`, `audit_logs`, or `query_logs`, [update the OTel Collector](#update-the-otel-collector). If the list is empty (`[]`), skip that procedure.

1. Check the provider's **Manually Provision Nodes** setting. This determines how you [update node_exporter](#update-node-exporter).

### Plan for restarts

Depending on the path you take, the procedures restart either only the OTel Collector or node_exporter, or the database processes one node at a time.

| Procedure | What restarts | Database impact |
| :-------- | :------------ | :-------------- |
| OTel Collector, metrics exporter | OTel Collector on all nodes | None |
| OTel Collector, audit log or query log exporter only | YB-Master and YB-TServer processes, one node at a time | Short pause on each node |
| node_exporter, YugabyteDB Anywhere provisions the nodes | Database processes, one node at a time | Short pause on each node |
| node_exporter, nodes provisioned manually | node_exporter only | None |

With a replication factor of 3 or more, the universe stays online during a rolling restart, but some queries may be retried. With a replication factor less than 3, plan a maintenance window.

## Update the OTel Collector

Any change to a universe's telemetry export configuration causes YugabyteDB Anywhere to reinstall the OTel Collector from the package of the installed YugabyteDB Anywhere version. YugabyteDB Anywhere rejects a request that changes nothing, so you make one small change.

If the universe exports metrics, change the metrics exporter. In this case, only the OTel Collector restarts, and the database keeps running. If the universe exports only audit logs or query logs, use the API to tag that exporter; YugabyteDB Anywhere then performs a rolling restart of the database.

{{<tabpane text=true >}}

  {{% tab header="New universe UI" %}}

Use this method only if the universe exports metrics to a single destination. The new universe UI keeps only the first metrics destination. If the universe exports metrics to more than one destination, or has no metrics export, use the API.

To update the OTel Collector using the new universe UI, do the following:

1. In the universe, navigate to **Settings > Telemetry Export**.
1. On the **Export Metrics** card, click **Metrics Export Configuration > Edit Metrics Export Configuration**.
1. Lower **Collection Timeout (s)** by 1 (for example, from 20 to 19), and click **Apply Changes**.
1. The **Confirm Configuration Change** dialog says that the change requires a rolling restart. For a metrics change on a VM universe, YugabyteDB Anywhere restarts only the OTel Collector, not the database. Click **Apply Changes**.
1. Wait until the task on the universe **Tasks** tab shows Success.
1. [Verify the OTel Collector](#verify-the-otel-collector) on each node.

  {{% /tab %}}

  {{% tab header="Classic UI" %}}

The classic UI **Export Metrics** dialog has no setting you can change, so you turn metrics export off and on again. No metrics are exported between the two tasks.

The dialog sends only the destination, so it drops exporter settings that were set using the API (such as tags, batch size, and metrics prefix). If the exporter has such settings, use the API instead.

To update the OTel Collector using the classic UI, do the following:

1. In the universe, navigate to the **Metrics** tab, click the gear icon, and choose **Export Metrics**.
1. Turn off **Export Metrics from this Universe** and click **Apply Changes**. Wait until the task on the **Tasks** tab shows Success.
1. Open **Export Metrics** again, turn on **Export Metrics from this Universe**, select the same export configuration, and click **Apply Changes**. Wait for Success.
1. [Verify the OTel Collector](#verify-the-otel-collector) on each node.

  {{% /tab %}}

  {{% tab header="API" %}}

{{< warning title="Do not set rolling_upgrade" >}}
Don't add `rolling_upgrade` to `upgrade_options` in the request. With `"rolling_upgrade": true`, YugabyteDB Anywhere restarts the database even for a metrics change. With `"rolling_upgrade": false`, YugabyteDB Anywhere restarts all nodes at the same time.
{{< /warning >}}

To update the OTel Collector using the API, do the following:

1. Save the current configuration, and keep a backup:

    ```sh
    curl -sk -H "X-AUTH-YW-API-TOKEN: $TOKEN" \
      "$YBA/api/v2/customers/$CUUID/universes/$UUUID/export-telemetry-configs" > current.json
    cp current.json current-backup.json
    ```

1. In `current.json`, find the first exporter in the `exporters` list under `metrics`. If `metrics` is null, use `audit_logs`, and then `query_logs`. Add a tag to the exporter's `additional_tags`, keeping any tags that are already there. Change nothing else. For example:

    ```json
    "additional_tags": { "otel_reinstall": "2026-12" }
    ```

    `additional_tags` is a field of each exporter in the `exporters` list. Don't put it next to `exporters` or `ysql_audit_config`.

    Verify that the file is still valid JSON:

    ```sh
    jq . current.json
    ```

    If you see `parse error`, fix the file (look for a missing comma or brace, or curly quotes added by a text editor) and check again.

1. Wrap the configuration in a `telemetry_config` key.

    If you tagged a `metrics` exporter, use the following command:

    ```sh
    jq '{telemetry_config: .}' current.json > request.json
    ```

    If you tagged an `audit_logs` or `query_logs` exporter, YugabyteDB Anywhere performs a rolling restart of the database and, by default, waits 3 minutes after each server restart. To shorten the wait, add `upgrade_options` as follows:

    ```sh
    jq '{upgrade_options: {sleep_after_master_restart_millis: 60000, sleep_after_tserver_restart_millis: 60000}, telemetry_config: .}' current.json > request.json
    ```

    The wait is an additional buffer after each node is ready; before moving to the next node, YugabyteDB Anywhere also checks that the node is safe to take down and that followers have caught up. Shorten the wait only if the universe runtime configuration options `yb.checks.nodes_safe_to_take_down.enabled` and `yb.checks.follower_lag.enabled` are true (the default).

1. Send the request. The response includes a `task_uuid`.

    ```sh
    curl -sk -X POST -H "X-AUTH-YW-API-TOKEN: $TOKEN" -H "Content-Type: application/json" \
      -d @request.json \
      "$YBA/api/v2/customers/$CUUID/universes/$UUUID/export-telemetry-configs"
    ```

1. Wait until the task status is `Success`, or monitor the universe **Tasks** tab. If the status is `Failure` or `Aborted`, see [Troubleshooting](#troubleshooting).

    ```sh
    curl -sk -H "X-AUTH-YW-API-TOKEN: $TOKEN" "$YBA/api/v1/customers/$CUUID/tasks/<task-uuid>" | jq .status
    ```

1. [Verify the OTel Collector](#verify-the-otel-collector) on each node.

The tag remains on the exported data. Let the team that consumes the metrics or logs know about the new tag.

  {{% /tab %}}

{{</tabpane >}}

### Verify the OTel Collector

Sign in to each database node using SSH. These commands assume `/home/yugabyte` is the yugabyte user's home directory; change the path if your nodes use a different one.

To verify the OTel Collector, do the following on each node:

1. Check that the OTel Collector includes the fixed brotli library:

    ```sh
    sudo grep -aoE 'andybalholm/brotli[[:space:]]+v[0-9.]+' /home/yugabyte/otel-collector/otelcol-contrib
    ```

    You should see `v1.2.7`. If you see `v1.2.0`, the OTel Collector was not reinstalled on this node; see [Troubleshooting](#troubleshooting).

1. Check that the OTel Collector is running:

    ```sh
    pgrep -a otelcol-contrib
    ```

    You should see one line of output.

## Update node_exporter {#update-node-exporter}

node_exporter is installed when a node is provisioned. To install the new version, you provision the node again. Use the method that matches the provider's **Manually Provision Nodes** setting.

| Manually Provision Nodes | Method | What restarts |
| :----------------------- | :----- | :------------ |
| Off (and all public cloud providers) | [YugabyteDB Anywhere provisions the nodes](#yugabytedb-anywhere-provisions-the-nodes) | Database processes, one node at a time |
| On | [Nodes are provisioned manually](#nodes-are-provisioned-manually) | node_exporter only |

### YugabyteDB Anywhere provisions the nodes

Use [Reprovision universe nodes](../../manage-deployments/reprovision-nodes/). For each node, YugabyteDB Anywhere checks that the node is safe to take down, stops the database processes, provisions the node again, starts the processes, and waits for the servers to be ready before it moves to the next node. Provisioning re-applies all host setup (OS settings, packages, and node agent), not only node_exporter.

Reprovision one node first. If it succeeds, reprovision the rest.

#### Install the server launcher (v2026.1.3.3) {#install-the-server-launcher}

In v2026.1.3.3, reprovisioning writes new yb-master and yb-tserver systemd units that start the servers using `/home/yugabyte/bin/yb-server-exec.sh`, but does not install that file (PLAT-23460). On a node without it, yb-master doesn't start, and the task fails on the first node. This is fixed in a later release.

These steps only add one file; the database processes keep running. The commands use the default paths (node agent in `/opt/yugabyte` and `/home/yugabyte` as the yugabyte user's home directory); change them if your nodes use other paths.

Before you reprovision, do the following on each database node:

1. Check that node agent on the node has the launcher template. The template is present after YugabyteDB Anywhere upgrades node agent to v2026.1.3.3.

    ```sh
    sudo ls -l /opt/yugabyte/node-agent/pkg/templates/server/yb-server-exec.sh.j2
    ```

    If the file doesn't exist, stop and contact {{% support-platform %}}.

1. Install the launcher:

    ```sh
    sudo install -m 0755 -o yugabyte -g yugabyte \
      /opt/yugabyte/node-agent/pkg/templates/server/yb-server-exec.sh.j2 \
      /home/yugabyte/bin/yb-server-exec.sh
    ```

1. Verify the result:

    ```sh
    sudo ls -l /home/yugabyte/bin/yb-server-exec.sh
    ```

    You should see `-rwxr-xr-x` with owner `yugabyte`.

#### Reprovision the nodes

{{<tabpane text=true >}}

  {{% tab header="UI" %}}

To reprovision the nodes using the UI, do the following:

1. In the universe, click **Actions > More > Reprovision Universe Nodes**.
1. Choose **Selected node**, select one node, and click **Reprovision Universe Nodes**. Wait for the task to show Success.
1. [Verify node_exporter](#verify-node-exporter) on that node.
1. Repeat for each of the remaining nodes, one node at a time.

Don't choose **All nodes in this Universe** after reprovisioning a single node. YugabyteDB Anywhere reprovisions that node again, and its database processes restart a second time. To reprovision the remaining nodes in batches (for example, one region at a time), use the API.

  {{% /tab %}}

  {{% tab header="API" %}}

To reprovision the nodes using the API, do the following:

1. Reprovision one node. Use the node name shown on the universe **Nodes** tab (for example, `yb-prod-n1`):

    ```sh
    curl -sk -X POST -H "X-AUTH-YW-API-TOKEN: $TOKEN" -H "Content-Type: application/json" \
      -d '{"nodeNames": ["<node-name>"]}' \
      "$YBA/api/v1/customers/$CUUID/universes/$UUUID/upgrade/provision_nodes"
    ```

    The response includes a `taskUUID`.

1. Check the task until the status is `Success`. If you see `Failure` or `Aborted`, stop and see [Troubleshooting](#troubleshooting).

    ```sh
    curl -sk -H "X-AUTH-YW-API-TOKEN: $TOKEN" "$YBA/api/v1/customers/$CUUID/tasks/<task-uuid>" | jq .status
    ```

1. [Verify node_exporter](#verify-node-exporter) on that node.

1. Reprovision the remaining nodes. List their node names, leaving out the nodes you have already reprovisioned; a node that is listed again is reprovisioned again.

    ```sh
    curl -sk -X POST -H "X-AUTH-YW-API-TOKEN: $TOKEN" -H "Content-Type: application/json" \
      -d '{"nodeNames": ["<node-name-2>", "<node-name-3>"]}' \
      "$YBA/api/v1/customers/$CUUID/universes/$UUUID/upgrade/provision_nodes"
    ```

    Within a request, YugabyteDB Anywhere reprovisions the nodes one at a time, with the same safety checks. Wait for the task as in step 2.

To control the order in which nodes are reprovisioned (for example, one region at a time, with a pause to check the universe between regions), send one request per group of nodes. To list node names by region and zone, use the following command:

```sh
curl -sk -H "X-AUTH-YW-API-TOKEN: $TOKEN" "$YBA/api/v1/customers/$CUUID/universes/$UUUID" \
  | jq -r '.universeDetails.nodeDetailsSet[] | "\(.cloudInfo.region)\t\(.cloudInfo.az)\t\(.nodeName)"' | sort
```

The reprovision API doesn't support canary upgrades. Don't add `canaryUpgradeConfig` (used for software upgrades) to the request: the API ignores fields it doesn't recognize, and reprovisions every node in `nodeNames` without pausing.

  {{% /tab %}}

{{</tabpane >}}

Reprovisioning doesn't use the `yb.upgrade.sleep_after_master_restart_ms` and `yb.upgrade.sleep_after_tserver_restart_ms` runtime configuration options, so changing them has no effect. The time per node is the time it takes to reprovision the node and bring it back.

### Nodes are provisioned manually

Run the provisioning script from the node agent package for your YugabyteDB Anywhere version (v2026.1.3.3 or later) on each node, limited to the node_exporter module. The database processes keep running; only node_exporter restarts. For more information about the script, see [Automatic provisioning without privileged access](../../prepare/server-nodes-software/software-on-prem/).

Do the following on one node first, as a user with sudo access, and then repeat on each remaining node:

1. Download and extract the node agent package. On ARM machines, use `arch=ARM64`.

    ```sh
    mkdir -p ~/ne-upgrade && cd ~/ne-upgrade
    curl -k --fail -H "X-AUTH-YW-API-TOKEN: <api-token>" \
      "https://<yba-host>/api/v1/node_agents/download?downloadType=package&os=LINUX&arch=AMD64" \
      > node-agent.tar.gz
    tar -xzf node-agent.tar.gz && ls
    ```

    The package extracts to a directory whose name starts with your YugabyteDB Anywhere version (for example, `2026.1.3.3-b3`). Change to that directory:

    ```sh
    cd <directory-name>
    ```

1. Check that the package has the new node_exporter:

    ```sh
    ls thirdparty/ | grep node_exporter
    ```

    You should see `node_exporter-1.13.1-fips.linux-amd64.tar.gz` (or `linux-arm64`). If you see nothing or a different version, stop and contact {{% support-platform %}}.

1. In `scripts/node-agent-provision.yaml`, enter the values you used when you first provisioned the node. The script rejects placeholder values such as `<number_of_cores>`.

1. Run only the node_exporter module of the script:

    ```sh
    cd scripts/
    sudo ./node-agent-provision.sh --specific_module ConfigureNodeExporter
    ```

    Near the end of the output, you should see `Node exporter setup is complete.` and `Pre-flight checks successful`.

1. [Verify node_exporter](#verify-node-exporter) on the node.

### Verify node_exporter {#verify-node-exporter}

To verify node_exporter, sign in to each database node using SSH, and do the following:

1. Check which binary is running:

    ```sh
    sudo systemctl cat node_exporter | grep ExecStart
    ```

    The path must contain `node_exporter-1.13.1-fips`.

1. Check the crypto library in the binary (use `linux-arm64` in the path on ARM machines):

    ```sh
    sudo grep -aoE 'golang.org/x/crypto[[:space:]]+v[0-9.]+' \
      /opt/prometheus/node_exporter-1.13.1-fips.linux-amd64/node_exporter | sort -u
    ```

    You should see `v0.58.0`.

1. Check that node_exporter responds (9300 is the default port):

    ```sh
    curl -s localhost:9300/metrics | grep node_exporter_build_info
    ```

    The output should include `version="1.13.1`.

### Remove old node_exporter files {#remove-old-node-exporter-files}

Installing the new version adds it next to the old one, but doesn't delete the old files. Security scanners read files on disk, and continue to report the vulnerabilities until you remove the old files.

To remove the old files, do the following on each node:

1. List the installed versions:

    ```sh
    sudo ls /opt/prometheus/
    ```

    You see one directory and one `.tar.gz` file for each version, for example `node_exporter-1.10.2.linux-amd64`.

1. Delete every `node_exporter-*` directory and file that is not 1.13.1-fips. For example, for version 1.10.2:

    ```sh
    sudo rm -rf /opt/prometheus/node_exporter-1.10.2.linux-amd64 \
      /opt/prometheus/node_exporter-1.10.2.linux-amd64.tar.gz
    ```

    Never delete the 1.13.1-fips directory; it contains the running binary.

1. Run step 3 of [Verify node_exporter](#verify-node-exporter) again to make sure node_exporter still responds.

## Troubleshooting

| Symptom | Cause | Resolution |
| :------ | :---- | :--------- |
| `Telemetry export config is same as existing config on universe ... No changes to apply.` | YugabyteDB Anywhere didn't detect a change. | Check that you saved the file after adding the tag. If you used the same tag value before, use a new value (for example, `2026-12-b`). |
| `Request body is required and must contain 'telemetry_config'` | The request isn't wrapped in `telemetry_config`. | Repeat step 3 of the API procedure, and send `request.json`, not `current.json`. |
| brotli shows `v1.2.0` after updating the OTel Collector | The OTel Collector wasn't reinstalled, or YugabyteDB Anywhere is earlier than v2026.1.3.3. | Check the YugabyteDB Anywhere version. If it is v2026.1.3.3 or later, update the OTel Collector again with a new tag value. |
| `ProvisionUniverseNodes is not supported for on-prem universes with manual provisioning` | The provider has **Manually Provision Nodes** turned on. | Use [Nodes are provisioned manually](#nodes-are-provisioned-manually). |
| `Node ... is running a user-level node agent ...` | Node agent on that node was installed manually, under the yugabyte user. | On that node, as the yugabyte user, run `systemctl --user disable --now yb-node-agent.service`, and then retry the task. |
| A reprovision task fails at `WaitForServer(type=MASTER)`, and `sudo journalctl _SYSTEMD_USER_UNIT=yb-master.service` on the node shows `Failed at step EXEC spawning /home/yugabyte/bin/yb-server-exec.sh` | The server launcher wasn't installed before reprovisioning. | [Install the server launcher](#install-the-server-launcher) on every node. Then, on the failed node, run `sudo -u yugabyte XDG_RUNTIME_DIR=/run/user/$(id -u yugabyte) systemctl --user restart yb-master`, and retry the task. |
| A reprovision task fails for another reason | YugabyteDB Anywhere stopped at that node. The database processes on that node may be down. | Don't start another action on the universe. Copy the error from the failed task and contact {{% support-platform %}}. You can retry the task after the cause is fixed. |
| `node_exporter-1.13.1-fips... not found` when running the provisioning script | The package's `thirdparty` directory has no node_exporter 1.13.1-fips file. | Make sure you ran the script from the package you downloaded from YugabyteDB Anywhere v2026.1.3.3 or later. If the file is still missing, contact {{% support-platform %}}. |
| `jsonschema validation failed ... got string, want integer` | A field in `node-agent-provision.yaml` still has a placeholder. | Enter a value for every field named in the error. |
| `Required package ... is not installed` | The script checks for some OS packages before it starts. | Install the package named in the error (for example, `sudo dnf install policycoreutils`), and run the script again. |
| The crypto library check prints nothing | The path is wrong, or the node isn't running the 1.13.1-fips build. | Run `sudo systemctl cat node_exporter \| grep ExecStart`, and repeat the check with the path it shows. If it still prints nothing, contact {{% support-platform %}}. |

You can't roll back to the previous binaries, and you shouldn't need to: neither procedure changes the configuration. If a node misbehaves after the update, don't delete anything. Collect a support bundle for the universe and contact {{% support-platform %}}.
