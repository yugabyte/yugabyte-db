---
title: Support bundle v2 in YugabyteDB Anywhere
headerTitle: Support bundle v2
linkTitle: Support bundle v2
description: Collect scoped support bundles with runtime diagnostics, size estimates, and resource limits on database nodes.
headcontent: Collect scoped diagnostics from a universe and YugabyteDB Anywhere
menu:
  stable_yugabyte-platform:
    identifier: support-bundle-v2
    parent: support-bundles
    weight: 20
type: docs
rightNav:
  hideH4: true
---

{{<tags/feature/ea idea="2607">}} Support bundle v2 is a new way to collect a [support bundle](../support-bundle-v1/) in YugabyteDB Anywhere (YBA), available in v2026.2.0.0 and later. Like the existing support bundle (v1), it gathers logs, configuration, and diagnostics from a universe and from YBA into a single `.tar.gz` archive that you can share with {{% support-platform %}}.

Support bundle v2 runs alongside v1. V1 bundles and their API, UI, and CLI are unchanged. V1 and v2 bundles are stored and listed separately.

Compared with v1, support bundle v2 adds the following:

- Narrower scope. Choose components, a time window to the second, and (using the CLI or API) specific nodes.
- Runtime diagnostics from each node: thread, memory, and RPC dumps (threadz, memz, rpcz, and mem-trackers), heap snapshots, CDC state, process statistics (top, ps, and pmap), transparent huge page and time zone settings, and a listing of the data directories.
- Read-only YSQL, YCQL, and yb-admin output, such as the top `pg_stat_statements` entries, terminated queries, recent slow queries, and the lists of masters, tablet servers, snapshots, and snapshot schedules.
- A size estimate before you collect.
- YBA-only bundles, which collect YBA application logs without a universe. Use them when no universe exists or none can be reached.
- CPU and memory limits for collection on each VM node (by default, 15% of one CPU core per node), with no sudo and no node reprovisioning.
- Redaction of sensitive flags in `server.conf` on the node, before the file leaves it.
- Partial results. An unreachable node or a failing component is skipped, and the rest of the bundle is still collected.

You can use support bundle v2 through the YBA UI, the [YBA CLI](../../../anywhere-automation/anywhere-cli/), and the YBA v2 [REST API](../../../anywhere-automation/anywhere-api/).

## Prerequisites

- YugabyteDB Anywhere v2026.2.0.0 or later.
- A role with the following permissions. For information on roles, see [Manage users and roles](../../../administer-yugabyte-platform/anywhere-rbac/).

    | Operation | Universe bundle | YBA-only bundle |
    | :--- | :--- | :--- |
    | Create | Debug Universe on the universe | Create Resource (Other) |
    | Estimate size | View Universe on the universe | View Resource (Other) |
    | List, view, download | View Universe on the universe, and View Resource (Other) | View Resource (Other) |
    | Delete | View Universe on the universe, and Delete Resource (Other) | Delete Resource (Other) |

- YBA must be able to reach the universe nodes the same way it does for other universe operations: using node agent or SSH on VM universes, and the Kubernetes API on Kubernetes universes. No additional ports are needed.
- To cap CPU and memory use on VM nodes (optional), cgroup v2 on the nodes, and a systemd user manager for the `yugabyte` user (that is, `systemctl --user` works for that user). Without them, collection still runs at low priority, but without caps. See [Resource use on database nodes](#resource-use-on-database-nodes).

## Enable support bundle v2

How you enable support bundle v2 depends on how you use it.

**YBA UI.** Set the **Enable Support Bundle V2 API in UI** Global runtime configuration option (config key `yb.support_bundle.ui_v2_enabled`) to true. The default is false. Refer to [Manage runtime configuration settings](../../../administer-yugabyte-platform/manage-runtime-config/). Only a Super Admin user can modify Global configuration settings.

While the option is on, the universe **Support Bundles** dialog creates, lists, downloads, and deletes v2 bundles, and lists only v2 bundles. Existing v1 bundles are not migrated. They remain available through the v1 API and `yba universe support-bundle` until they expire, and they reappear in the dialog when you set the option back to false. V2 bundles that already exist are kept until you delete them or they expire, and you can still reach them using the CLI and API.

**YBA CLI.** Set the `YBA_FF_PREVIEW` [environment variable](../../../anywhere-automation/anywhere-cli/#environment-variables) to `true`. Without it, the `support-bundlev2` commands aren't available.

**REST API.** No setting is required. The API is in preview, so request and response formats can change.

The following existing support bundle settings also apply to v2:

- `yb.support_bundle.onprem_enabled` and `yb.support_bundle.k8s_enabled` (both default true) allow bundles for on-premises and Kubernetes universes.
- `yb.support_bundle.allow_cores_collection` (default true) allows core files. When it is false, a request that includes core files is rejected.

## Components

The CLI and API accept the following component names. The CLI also accepts the group names `Files`, `Bash`, `YSQL`, `YCQL`, `YbAdmin`, and `YBA`.

### YBA-level components

Collected once per bundle, into the `YBA/` directory of the archive.

| Component | Collects |
| :--- | :--- |
| `ApplicationLogs` | YBA application logs (`application-log-*` files) in the bundle's time window. |
| `YbaMetadata` | YBA metadata, the same as the v1 [YBA Metadata](../support-bundle-v1/#yba-metadata) component. |
| `TabletReport` | Tablet report from the master leader. |
| `ClusterConfig` | The master's cluster configuration, and the YBA placement information for each cluster. |
| `PrometheusMetrics` | Prometheus metrics dump. By default, remote read in binary format over 15 minutes. |
| `PerfAdvisor` | [Perf Advisor](../support-bundle-v1/#perf-advisor-collector) data over 60 minutes. The UI offers this component only when the universe is registered with Perf Advisor. |
| `K8sInfo` | Kubernetes information. Kubernetes universes only. |

### Node files

The `Files` group. Collected from each selected node, into a directory named for the node.

| Component | Collects |
| :--- | :--- |
| `SystemLogs` | OS logs under `/var/log` (`messages`, `syslog`, and their rotations) and the systemd journal, in the window. Runs as the provider's SSH user with sudo. VM universes only. |
| `UniverseLogs` | YB-Master and YB-TServer logs (file names containing `WARNING` are skipped), PostgreSQL logs, YSQL Connection Manager logs, and the node provisioning log, in the window. PostgreSQL audit logs are filtered out by default. |
| `OutputFiles` | `master.out` and `tserver.out`. |
| `ErrorFiles` | `master.err` and `tserver.err`. |
| `GFlags` | YB-Master and YB-TServer `server.conf`, redacted on the node. |
| `Instance` | YB-Master and YB-TServer instance files. |
| `ConsensusMeta` | Consensus metadata. |
| `TabletMeta` | Tablet metadata. |
| `NodeAgent` | Node agent logs and configuration. VM universes only. |
| `NodeHealthLogs` | Daily node health check logs in the window, and the node_exporter text files. |
| `CoreFiles` | The most recent core files. By default, 1 core file of up to 25 GB. |
| `YbcLogs` | YB Controller logs, and its `server.conf` (redacted on the node). |

### Runtime diagnostics

The `Bash` group. Collected from each selected node. Each has a 300-second timeout.

| Component | Collects |
| :--- | :--- |
| `collect_top_ps_pmap_stats` | Process statistics from top, ps, and pmap. |
| `collect_thp_and_timezone_settings` | Transparent huge page and time zone settings. |
| `collect_data_dir_map` | Listing of the data directories, capped at 200,000 lines per listing. |
| `collect_threadz_memz_rpcz_stats` | threadz, memz, rpcz, and mem-trackers from the YB-Master and YB-TServer web endpoints. |
| `collect_heap_snapshot` | Current and peak heap snapshots from YB-Master and YB-TServer. |
| `collect_cdc_state` | Contents of the `cdc_state` table. |

### Queries and commands

The `YSQL`, `YCQL`, and `YbAdmin` groups. All statements are read-only. Each has a 60-second timeout.

| Component | Runs on | Collects |
| :--- | :--- | :--- |
| `ysql_yugabyte_queries` | Each node with a YB-TServer | In the `yugabyte` database: the list of databases, the first 20 rows of `pg_stat_statements` and of `yb_terminated_queries`, and the statements behind terminated queries. |
| `ysql_system_platform_queries` | One node per bundle | In the `system_platform` database: the 20 most recent slow query samples. |
| `ycql_queries` | Each node with a YB-TServer | Keyspaces, and the first 20 rows of `system_schema.tables` and `system.local`. Skipped when YCQL authentication is enabled on the universe. |
| `yb_admin_commands` | One node per bundle | `list_all_masters`, `list_all_tablet_servers`, `list_snapshots`, and `list_snapshot_schedules`. |

### Default collection

- YBA UI: the components you select in the dialog, over the time range you choose, from all nodes. Every runtime diagnostic and every query and command component is also collected.
- CLI: without `--components`, every component, from all nodes, over the last 24 hours. With `--components`, only the components and groups you name.
- REST API: the components listed in `components`. Every runtime diagnostic and every query and command component is also collected. To collect a narrower set, use the CLI.

If you don't specify a time window, the bundle covers the last 24 hours. With only an end time, the window starts 24 hours before it; with only a start time, it ends now.

## Create a support bundle

You can create a support bundle using the YBA UI, the YBA CLI, or the REST API.

### Use the YBA UI

To create a support bundle in the YBA UI, do the following:

1. Make sure that `yb.support_bundle.ui_v2_enabled` is set to true. See [Enable support bundle v2](#enable-support-bundle-v2).

1. Open the universe and click **Actions > Support Bundles**.

1. Click **Create Support Bundle**.

1. Select the date range and the components to include, and set the Prometheus and Perf Advisor options if you selected those components. For information about the components, see [Components](#components).

1. Optionally, click **Estimate Uncompressed Support Bundle Size** to see how large the bundle will be.

1. Click **Create Bundle**.

    The bundle is listed with the status **Creating**, and the list refreshes every 10 seconds until collection finishes. When finished, the bundle's status is **Ready**.

You can download a bundle when its status is **Ready**, and delete bundles that you no longer need.

The dialog doesn't let you choose nodes. To collect from specific nodes, use the [CLI](#use-the-yba-cli) or the [REST API](#use-the-rest-api).

### Use the YBA CLI

All `support-bundlev2` commands require `YBA_FF_PREVIEW=true`. The command is also available as `yba universe sb2`. For the full list of flags, see the [yba universe support-bundlev2](https://github.com/yugabyte/yugabyte-db/blob/2026.2/managed/yba-cli/docs/yba_universe_support-bundlev2.md) command reference.

| Command | Description |
| :--- | :--- |
| `yba universe support-bundlev2 estimate` | Estimate the bundle size. Nothing is collected. |
| `yba universe support-bundlev2 create` | Create a bundle. By default, the command waits for collection to finish; use the global `--wait=false` flag to return immediately. |
| `yba universe support-bundlev2 list` (`ls`) | List bundles, newest first. |
| `yba universe support-bundlev2 download` | Download a bundle that has finished successfully. |
| `yba universe support-bundlev2 delete` (`rm`, `remove`) | Delete a bundle. |

The commands accept the following flags.

| Flag | Commands | Description |
| :--- | :--- | :--- |
| `-n`, `--name` | All | Universe name. Omit it for a YBA-only bundle. |
| `--components` | `create`, `estimate` | Comma-separated component or group names. Default: every component. |
| `--start-time`, `--end-time` | `create`, `estimate` | Collection window in RFC3339 format with a time zone, such as `2026-10-22T08:00:00Z`. The end time can't be in the future. Default: the last 24 hours. |
| `--node-names` | `create`, `estimate` | Comma-separated node names for node-level components. Default: all nodes. YBA-level components are collected once regardless. Not allowed for YBA-only bundles. |
| `--manifest-file` | `create`, `estimate` | Path to the support bundle manifest. Default: the manifest that ships with YBA, when you run the CLI on the YBA host. |
| `--dry-run` | `create`, `estimate` | Print the request without sending it. |
| `-f`, `--force` | All | Skip the confirmation prompt that `create` and `delete` show. |
| `-u`, `--uuid` | `download`, `delete` | Bundle UUID. Required. |
| `--path` | `download` | Destination directory. Default: the CLI configuration directory. |

The CLI builds each request from the support bundle manifest that ships with YBA, `<devops home>/bin/support_bundlev2_manifest.yaml`. On the YBA host, the CLI finds the manifest automatically, using the `DEVOPS_HOME` environment variable or the `yb.devops.home` setting in the YBA configuration file. On any other machine, copy the file from the YBA host and pass it using `--manifest-file`. Use the manifest from the same YBA version, as YBA rejects components that its own manifest doesn't define.

The following examples use a universe named `my-universe` with nodes `yb-my-universe-n1` and `yb-my-universe-n2`. Replace `<BUNDLE_UUID>` with the UUID that `create` or `list` returns.

```sh
export YBA_FF_PREVIEW=true

# Estimate the size of a scoped bundle
yba universe support-bundlev2 estimate -n my-universe \
  --components UniverseLogs,GFlags,yb_admin_commands \
  --start-time 2026-10-22T08:00:00Z --end-time 2026-10-22T09:00:00Z

# Create the bundle from two nodes, without prompting
yba universe support-bundlev2 create -n my-universe \
  --components UniverseLogs,GFlags,yb_admin_commands \
  --start-time 2026-10-22T08:00:00Z --end-time 2026-10-22T09:00:00Z \
  --node-names yb-my-universe-n1,yb-my-universe-n2 -f

# List bundles, then download one
yba universe support-bundlev2 list -n my-universe
yba universe support-bundlev2 download -n my-universe -u <BUNDLE_UUID> --path /tmp

# Create a YBA-only bundle (no universe)
yba universe support-bundlev2 create --components ApplicationLogs -f
```

### Use the REST API

Authenticate using an [API token](../../../anywhere-automation/#authentication) in the `X-AUTH-YW-API-TOKEN` header. All paths are under `/api/v2/customers/{cUUID}`.

| Method | Path | Description |
| :--- | :--- | :--- |
| POST | `/universes/{uniUUID}/support-bundles` | Create a universe bundle. |
| POST | `/universes/{uniUUID}/support-bundles/page` | List a universe's bundles (paged). |
| GET | `/universes/{uniUUID}/support-bundles/{sbUUID}` | Get a bundle's request and status. |
| GET | `/universes/{uniUUID}/support-bundles/{sbUUID}/download` | Download a bundle. |
| DELETE | `/universes/{uniUUID}/support-bundles/{sbUUID}` | Delete a bundle. |
| POST | `/support-bundles/yba` | Create a YBA-only bundle. |
| POST | `/support-bundles/yba/page` | List YBA-only bundles (paged). |
| GET | `/support-bundles/yba/{sbUUID}` | Get a YBA-only bundle. |
| GET | `/support-bundles/yba/{sbUUID}/download` | Download a YBA-only bundle. |
| DELETE | `/support-bundles/yba/{sbUUID}` | Delete a YBA-only bundle. |
| GET | `/support-bundle/components` | List the component types. |

The create request takes the following main fields.

| Field | Description |
| :--- | :--- |
| `components` | Required. Components to collect. See [Components](#components). |
| `start_date`, `end_date` | Collection window. Default: the last 24 hours. |
| `node_names` | Nodes for node-level components. Default: all nodes. Names that don't exist are ignored if at least one name matches. |
| `filter_pg_audit_logs` | Filter PostgreSQL audit logs out of universe logs. |
| `max_num_recent_cores`, `max_core_file_size` | Core file limits. Default: 1 core file, 25000000000 bytes. |
| `prom_dump_start_date`, `prom_dump_end_date`, `prom_export_type`, `prom_metrics_format`, `prometheus_metrics_types`, `prom_queries` | Prometheus options, the same as for the v1 [Prometheus metrics](../support-bundle-v1/#prometheus-metrics) component. |
| `pa_dump_start_date`, `pa_dump_end_date`, `pa_metrics_format` | Perf Advisor options. |

A create request returns `task_uuid` and `resource_uuid` (the bundle UUID) without waiting for collection to finish. Poll the bundle until `info.status` is `Success`, then download it.

A YBA-only create request uses a different request format from a universe request. To build one, run `yba universe support-bundlev2 create --components ApplicationLogs --dry-run` and use the request it prints.

The following examples use these environment variables, which you set first:

- `YBA_HOST`: the YBA host address.
- `YBA_API_TOKEN`: your [API token](../../../anywhere-automation/#authentication).
- `CUSTOMER_UUID`: your [customer ID](../../../anywhere-automation/#customer-id).
- `UNIVERSE_UUID`: the [universe ID](../../../anywhere-automation/#universe-id).

Replace `<BUNDLE_UUID>` with the `resource_uuid` that the create request returns.

Create a bundle:

```sh
curl -s -X POST \
  -H "X-AUTH-YW-API-TOKEN: $YBA_API_TOKEN" -H "Content-Type: application/json" \
  "https://$YBA_HOST/api/v2/customers/$CUSTOMER_UUID/universes/$UNIVERSE_UUID/support-bundles" \
  -d '{
        "components": ["UniverseLogs", "GFlags", "YbaMetadata", "TabletReport"],
        "start_date": "2026-10-22T08:00:00Z",
        "end_date": "2026-10-22T09:00:00Z"
      }'
```

```output.json
{"task_uuid": "...", "resource_uuid": "<BUNDLE_UUID>"}
```

Check the bundle status, and download the bundle when `info.status` is `Success`:

```sh
# Check the bundle status
curl -s -H "X-AUTH-YW-API-TOKEN: $YBA_API_TOKEN" \
  "https://$YBA_HOST/api/v2/customers/$CUSTOMER_UUID/universes/$UNIVERSE_UUID/support-bundles/<BUNDLE_UUID>"

# Download the bundle
curl -s -OJ -H "X-AUTH-YW-API-TOKEN: $YBA_API_TOKEN" \
  "https://$YBA_HOST/api/v2/customers/$CUSTOMER_UUID/universes/$UNIVERSE_UUID/support-bundles/<BUNDLE_UUID>/download"
```

The API returns the following errors:

| Code | Cause |
| :--- | :--- |
| 400 | Invalid request. For example, no components; nothing left to collect on a Kubernetes universe after the components a pod can't provide are dropped; none of the `node_names` exist; core files requested while core collection is disabled; or a start date after the end date. |
| 404 | The customer, universe, or bundle doesn't exist, or the bundle belongs to another universe. Also returned when downloading a bundle that hasn't finished successfully. |
| 409 | Deleting a bundle that is still running. |
| 500 | The YBA support bundle manifest is missing or unreadable, or another server error. |

## Bundle status and retention

A bundle's status is `Running` (**Creating** in the UI) while collecting, and then `Success` (**Ready** in the UI), `Failed`, or `Aborted`. The create task appears on the universe **Tasks** page, where you can abort it.

You can download a bundle only after it finishes successfully, and you can't delete a bundle while it is running.

Bundles are deleted automatically as follows:

- Successful bundles expire `yb.support_bundle.retention_days` days after creation (default 10). The API reports this as `expiration_date`.
- Failed and aborted bundles are deleted by the cleanup job, which runs every 24 hours. The same job deletes expired bundles.
- Destroying a universe deletes its v2 bundles.

A bundle that is still collecting when YBA restarts is marked `Failed`. Create it again.

## Bundle contents

The archive is named `yb-support-bundle-<universe name>-<yyyyMMddHHmmss.SSS>-logs.tar.gz` (`yb-support-bundle-yba-…` for YBA-only bundles) and is stored on the YBA host. It contains the following:

- `manifest.json`: the request, including the components, window, and settings.
- One directory per reachable node, containing the node files, one directory per runtime diagnostic, and the YSQL, YCQL, and yb-admin output files (`<component>_output_<timestamp>.txt`).
- `YBA/`: YBA-level components, in `application_logs/`, `metadata/`, `TabletReport/`, `ClusterConfig/`, `promdump/`, and `pa/`.

A bundle finishes as `Success` even if some nodes were unreachable or some components failed. Skipped nodes and failed components are reported only in the YBA application log.

## Resource use on database nodes

On VM universes, YBA limits the CPU and memory that support bundle commands use on each node, while `yb.support_bundle.cgroup.enabled` is true (the default). All support bundle commands on a node share one budget, even when several bundles run at once:

- CPU: 15% of one core (`yb.support_bundle.cgroup.cpu_percent`).
- Memory: a soft limit of 3% and a hard limit of 5% of the node's available memory (`yb.support_bundle.cgroup.memory_soft_percent` and `yb.support_bundle.cgroup.memory_hard_percent`), never below 64 MiB and 128 MiB respectively.

Each command also runs at the lowest CPU and I/O priority (nice 19, ionice best-effort 7), and the kernel's OOM killer picks it before the database processes.

Where the kernel can't apply a CPU quota for the `yugabyte` user, YBA enforces the CPU limit by pausing file and diagnostic collection for part of each 100 ms period. YSQL, YCQL, and yb-admin commands are never paused; they share only the memory limits.

Out-of-range values are corrected, not rejected. A CPU value of 0 or less becomes 15, and a value above 100 becomes 100. A negative memory value becomes its default, and a soft limit above the hard limit is lowered to match it. A memory value of 0 turns that limit off.

The CPU limit slows collection deliberately. If a bundle takes too long, temporarily raise `yb.support_bundle.cgroup.cpu_percent`, or narrow the bundle.

The limits have the following exceptions:

- They don't apply to Kubernetes universes.
- On nodes with cgroup v1, or where the `yugabyte` user has no systemd user manager, commands run at the lowest priority but with no CPU or memory cap.
- `SystemLogs` runs as the provider's SSH user, outside the CPU and memory limits.
- Disk I/O and network bandwidth are not limited.

## Kubernetes universes

On Kubernetes universes, support bundle v2 behaves as follows:

- `SystemLogs` and `NodeAgent` are not collected, because a pod has neither the host's `/var/log` nor a node agent.
- `YbcLogs`, `collect_cdc_state`, `collect_threadz_memz_rpcz_stats`, and the YSQL and YCQL queries are collected from YB-TServer pods only.
- `OutputFiles` and `ErrorFiles` are empty, because the processes log to stdout in a pod.
- The Node Export Prometheus metrics type is dropped unless the node_exporter sidecar is enabled.
- `K8sInfo` is collected only on Kubernetes universes.

## Sensitive data

Support bundle v2 handles sensitive data as follows:

- `server.conf` (`GFlags` and `YbcLogs`) is redacted on the node before it is copied to YBA. If the file can't be redacted, it is left out of the bundle, and YBA logs an error.
- PostgreSQL audit logs are filtered out of universe logs by default.
- Core files can be turned off globally using `yb.support_bundle.allow_cores_collection`.
- Only components defined in the manifest that ships with YBA can run. A request can't add scripts, queries, or commands.
- Archives are stored unencrypted on the YBA host. Access is controlled by the [permissions](#prerequisites), and all create and delete calls are recorded in the audit log (target type **SupportBundle**, actions **Create** and **Delete**).

Logs, YBA metadata, and query output can still contain personal or sensitive data. Review a bundle before sharing it outside your organization.

## Runtime configuration

The following [runtime configuration](../../../administer-yugabyte-platform/manage-runtime-config/) options control support bundle v2. Changes apply to the next bundle without a restart, except for `yb.support_bundle.retention_days`.

| Key | Scope | Default | Description |
| :--- | :--- | :--- | :--- |
| `yb.support_bundle.ui_v2_enabled` | Global | false | YBA UI uses support bundle v2. |
| `yb.support_bundle.cgroup.enabled` | Global | true | Apply CPU and memory limits on VM nodes. |
| `yb.support_bundle.cgroup.cpu_percent` | Global | 15 | CPU limit per node, in percent of one core (1–100). |
| `yb.support_bundle.cgroup.memory_soft_percent` | Global | 3 | Soft memory limit per node, in percent of available memory (minimum 64 MiB; 0 turns it off). |
| `yb.support_bundle.cgroup.memory_hard_percent` | Global | 5 | Hard memory limit per node, in percent of available memory (minimum 128 MiB; 0 turns it off). |
| `yb.support_bundle.estimate_script_timeout` | Global | 2 minutes | Longest each size estimate script runs. A component still running when the timeout is reached counts as 0. |
| `yb.support_bundle.allow_cores_collection` | Global | true | Allow core files. |
| `yb.support_bundle.onprem_enabled`, `yb.support_bundle.k8s_enabled` | Global | true | Allow bundles for on-premises and Kubernetes universes. |
| `yb.support_bundle.default_prom_dump_range` | Global | 15 | Default Prometheus window, in minutes. |
| `yb.support_bundle.default_pa_dump_range` | Global | 60 | Default Perf Advisor window, in minutes. |
| `yb.support_bundle.application_logs_regex_pattern` | Global | Matches `application-log-<date>` files | YBA application log files to collect. |
| `yb.support_bundle.universe_logs_regex_pattern`, `yb.support_bundle.postgres_logs_regex_pattern`, `yb.support_bundle.connection_pooling_logs_regex_pattern` | Universe | Matches YB-Master and YB-TServer logs (excluding `WARNING` files), PostgreSQL logs, and YSQL Connection Manager logs, respectively | Universe log files to collect. |
| `yb.support_bundle.system_logs_regex_pattern` | Universe | Matches `messages` and `syslog`, and their rotations | `/var/log` files that `SystemLogs` collects. |
| `yb.support_bundle.collect_journald_logs` | Universe | true | Also collect the systemd journal with `SystemLogs`. |
| `yb.support_bundle.retention_days` | Static (requires a YBA restart) | 10 | Days a successful bundle is kept. |

## Best practices

- Estimate the size first. If the bundle is large, narrow the time window, the components, or the nodes.
- Use the shortest time window that covers the incident.
- Leave out `CoreFiles` unless {{% support-platform %}} asks for it; a core file can be up to 25 GB.
- Keep the resource limits on. On busy nodes, lower `yb.support_bundle.cgroup.cpu_percent` for less impact, at the cost of slower collection.
- If a universe is unreachable, create a YBA-only bundle to capture the YBA application logs.
- Download bundles promptly. Successful bundles are deleted after 10 days by default.
- Review a bundle before sharing it outside your organization.
