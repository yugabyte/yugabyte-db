---
title: Upgrade logical replication slots for transactional DDL
headerTitle: Upgrade replication slots for transactional DDL
linkTitle: CDC transactional DDL
description: Prepare logical replication slots created before v2026.2 for transactional DDL when you upgrade YugabyteDB to v2026.2 or later.
headcontent: Prepare existing replication slots when you upgrade YugabyteDB to v2026.2 or later
menu:
  stable:
    identifier: upgrade-logical-replication-transactional-ddl
    parent: manage-upgrade-deployment
    weight: 707
type: docs
---

Starting in v2026.2, logical replication supports [transactional DDL](../../additional-features/change-data-capture/using-logical-replication/advanced-topic/#transactional-ddl). To stream DDLs and publication changes made in transaction blocks, a replication slot reads them from the system catalog. Every replication slot created before the upgrade to v2026.2 or later is finalized must be prepared for this during the upgrade, whether or not you use transactional DDL.

You don't need these steps for gRPC streams, or for slots created after the upgrade to v2026.2 or later is finalized.

## Check how each slot detects publication changes

The steps for a slot depend on how it detects publication changes. A slot gets its mode when it is created, based on the version and flags of the universe at the time. To check the mode of each slot, run [yb-admin list_change_data_streams](../../admin/yb-admin/#list-change-data-streams):

```output
streams {
  stream_id: "3cc3262efd27cbbcc347334e2db6a76a"
  ...
  cdcsdk_ysql_replication_slot_name: "demo_slot"
  detect_publication_changes_implicitly: true
  ...
}
```

- If the stream of the slot has `detect_publication_changes_implicitly: true`, the slot uses [implicit publication detection](../../additional-features/change-data-capture/using-logical-replication/advanced-topic/#implicit-publication). You prepare it after you finalize the upgrade. See [Prepare slots that use implicit publication detection](#prepare-slots-that-use-implicit-publication-detection).
- Otherwise, the slot uses [periodic publication detection](../../additional-features/change-data-capture/using-logical-replication/advanced-topic/#periodic-publication). It must be converted to implicit publication detection, which requires pausing it after all nodes run the new version, but before you finalize the upgrade. See [Convert slots that use periodic publication detection](#convert-slots-that-use-periodic-publication-detection).

{{< warning title="Important" >}}
A slot that uses periodic publication detection and isn't paused before you finalize the upgrade becomes unusable, and you must drop it and [re-snapshot](../../additional-features/change-data-capture/using-logical-replication/upgrade-connector/#when-a-re-snapshot-is-required).
{{< /warning >}}

After the upgrade is finalized, the connector fails to start streaming from a slot that uses implicit publication detection until the slot is prepared, with an error similar to the following:

```output
Replication slot <slot-name> lacks the catalog tables used to decode transactional DDL. Stop its consumer and run 'yb-admin prepare_replication_slots_for_transactional_ddl <slot-name>'
```

The following steps use [yb-admin](../../admin/yb-admin/) and [yb-ts-cli](../../admin/yb-ts-cli/). Run yb-admin with `--master_addresses <master-addresses>`, the comma-separated list of YB-Master hosts and ports.

## Raise the retention flags

The connector is stopped during the following steps, and must resume before the slot expires. Before you stop the connector, raise the following flags to at least 24 hours (86400 seconds):

| Server | Flags |
| :--- | :--- |
| All YB-Masters | `cdc_wal_retention_time_secs`, `cdc_intent_retention_ms`, `log_min_seconds_to_retain`, `cdc_min_replicated_index_considered_stale_secs_master` |
| All YB-TServers | `cdc_wal_retention_time_secs`, `cdc_intent_retention_ms` |

Set the flags at runtime using `yb-ts-cli set_flag`, and also in the flags configuration of each server so that the values survive the remaining restarts of the upgrade. Raise `cdc_wal_retention_time_secs` before `cdc_intent_retention_ms`, because `cdc_intent_retention_ms` can't exceed `cdc_wal_retention_time_secs * 1000`.

For example, on a YB-TServer:

```sh
./bin/yb-ts-cli --server_address=<tserver-host>:9100 set_flag cdc_wal_retention_time_secs 86400
./bin/yb-ts-cli --server_address=<tserver-host>:9100 set_flag cdc_intent_retention_ms 86400000
```

On a YB-Master:

```sh
./bin/yb-ts-cli --server_address=<master-host>:7100 set_flag cdc_wal_retention_time_secs 86400
./bin/yb-ts-cli --server_address=<master-host>:7100 set_flag cdc_intent_retention_ms 86400000
./bin/yb-ts-cli --server_address=<master-host>:7100 set_flag log_min_seconds_to_retain 86400
./bin/yb-ts-cli --server_address=<master-host>:7100 set_flag cdc_min_replicated_index_considered_stale_secs_master 86400
```

When you revert the flags at the end of the procedure, restore the original values both at runtime and in the flags configuration of each server. Otherwise, the next restart brings back the 24-hour retention. Revert `cdc_intent_retention_ms` before `cdc_wal_retention_time_secs`.

{{< note title="Universes managed by YugabyteDB Anywhere" >}}
To set flags in YugabyteDB Anywhere, [edit the universe flags](../../yugabyte-platform/scale-deployments/edit-config-flags/). Until the upgrade is finalized, YugabyteDB Anywhere rejects flag edits. To allow them, first set the following [runtime configuration](../../yugabyte-platform/administer-yugabyte-platform/manage-runtime-config/) keys to true:

- `yb.gflags.allow_during_prefinalize`, for the universe. Without it, the edit fails with the error `Cannot upgrade gflags on universe in state PreFinalize`.
- `yb.skip_runtime_gflag_validation`, globally. Only a Super Admin can set it. Without it, the edit fails with the error `function yb_pg_validate_conf_file(unknown, unknown, unknown) does not exist`, because this function is created only when the upgrade is finalized.

The YugabyteDB Anywhere UI doesn't show `yb.gflags.allow_during_prefinalize`, so set it using the API. For example:

```sh
curl --request PUT \
  --url 'https://<yba-host>/api/v1/customers/<customer-uuid>/runtime_config/<universe-uuid>/key/yb.gflags.allow_during_prefinalize' \
  --header 'Content-Type: text/plain' \
  --header 'X-AUTH-YW-API-TOKEN: <api-token>' \
  --data-raw 'true'
```

To set `yb.skip_runtime_gflag_validation`, use the global scope UUID `00000000-0000-0000-0000-000000000000` in place of `<universe-uuid>`. Set both keys back to false after the upgrade is finalized.
{{< /note >}}

## Prepare slots that use implicit publication detection

Use these steps only if every slot in the universe uses implicit publication detection. If any slot uses periodic publication detection, follow [Convert slots that use periodic publication detection](#convert-slots-that-use-periodic-publication-detection), which covers both kinds of slots.

1. Upgrade YB-Masters and YB-TServers to the new version as described in [Upgrade YugabyteDB](../upgrade-deployment/).

1. [Raise the retention flags](#raise-the-retention-flags).

1. Stop the connector.

1. [Finalize the upgrade](../upgrade-deployment/#a-finalize-phase).

1. Prepare the replication slots using [prepare_replication_slots_for_transactional_ddl](../../admin/yb-admin/#prepare-replication-slots-for-transactional-ddl):

    ```sh
    ./bin/yb-admin \
        --master_addresses <master-addresses> \
        prepare_replication_slots_for_transactional_ddl
    ```

    Without a slot name, the command prepares every replication slot in the universe. To prepare a single slot, pass its name as an argument.

    ```output
    Invalidated the CDC stream metadata caches on 3 masters
    Prepared replication slots for transactional DDL: [demo_slot]
    ```

    The command also marks every slot that uses periodic publication detection and isn't paused as unusable. It doesn't prepare such a slot.

    If the command reports a YB-Master that it can't reach, fix the YB-Master and run the command again. It is safe to run the command more than once.

1. Start the connector.

1. After the connector has caught up, [revert the flags](#raise-the-retention-flags) you raised to their original values.

## Convert slots that use periodic publication detection

To convert a slot to implicit publication detection, you set a catalog barrier on the slot, let the connector stream every change up to the barrier, and pause the slot. After you finalize the upgrade, `prepare_replication_slots_for_transactional_ddl` converts the paused slot, and the connector resumes from the barrier.

For these steps, use YugabyteDB connector version [dz.2.5.2.yb.2026.1.2.0.1](/stable/releases/cdc-connector/logical-replication/#dz.2.5.2.yb.2026.1.2.0.1) or later.

If you have slots of both kinds, perform steps 1 to 7 for each slot that uses periodic publication detection, and stop the connectors of slots that use implicit publication detection before you finalize the upgrade. A single run of `prepare_replication_slots_for_transactional_ddl` handles both kinds of slots.

1. Upgrade YB-Masters and YB-TServers to the new version as described in [Upgrade YugabyteDB](../upgrade-deployment/), but don't finalize the upgrade.

    Perform the following steps only after all YB-Masters and YB-TServers run the new version. Don't create replication slots from this point until the upgrade is finalized.

1. [Raise the retention flags](#raise-the-retention-flags).

    If the universe ran a version earlier than v2026.1 before this upgrade, also set `cdc_enable_dynamic_schema_changes` to true on all YB-Masters and YB-TServers, at runtime and in the flags configuration. Finalizing the upgrade promotes this AutoFlag to true, but the catalog barrier needs it before then. Without it, `set_replication_slot_catalog_barrier` fails with the error `Replication slots can't detect publication changes implicitly on this universe`.

1. Stop the connector.

1. Set a catalog barrier on the slot using [set_replication_slot_catalog_barrier](../../admin/yb-admin/#set-replication-slot-catalog-barrier):

    ```sh
    ./bin/yb-admin \
        --master_addresses <master-addresses> \
        set_replication_slot_catalog_barrier <slot-name>
    ```

    The command prints the barrier time. The 24-hour window for preparing the slot starts at this time.

    ```output
    Catalog barrier of replication slot demo_slot is at <hybrid-time>
    ```

1. Pause the slot using [pause_replication_slot](../../admin/yb-admin/#pause-replication-slot):

    ```sh
    ./bin/yb-admin \
        --master_addresses <master-addresses> \
        pause_replication_slot <slot-name> [<timeout-secs>]
    ```

    The command waits until the slot's restart time reaches the barrier time, and then pauses the slot. The default timeout is 1800 seconds (30 minutes). If the command times out, run it again.

    ```output
    Waiting up to 1800 seconds for the restart time of replication slot demo_slot to reach its catalog barrier time
    Paused replication slot demo_slot
    ```

1. While the pause command waits, start the connector with [heartbeat.interval.ms](../../additional-features/change-data-capture/using-logical-replication/yugabytedb-connector-properties/#heartbeat-interval-ms) set, for example, to 10000 (10 seconds).

    Without heartbeats, the connector acknowledges a transaction only after it receives a later one. Because the slot sends nothing after the barrier, the last transaction before the barrier is never acknowledged, and the pause times out.

    The connector streams the changes committed up to the barrier time, and nothing after it, so its lag grows until you resume it after the upgrade. After the connector has acknowledged every change up to the barrier time, the slot's restart time moves to the barrier time within 60 seconds, and the pause completes.

1. After the pause completes, stop the connector.

    Pausing a slot doesn't stop a connector that is already streaming from it.

    Until you finalize the upgrade and prepare the slot, or release the slot, a connector can't start streaming from a paused slot, and fails with an error similar to the following:

    ```output
    Replication slot <slot-name> is paused for conversion to an implicit slot. Run 'yb-admin prepare_replication_slots_for_transactional_ddl' after finalizing the upgrade to convert it, or 'yb-admin release_replication_slot <slot-name>' to stream it without converting it
    ```

1. [Finalize the upgrade](../upgrade-deployment/#a-finalize-phase).

1. Within 24 hours (the value of `cdc_intent_retention_ms` that you set) of setting the catalog barrier, prepare the replication slots using [prepare_replication_slots_for_transactional_ddl](../../admin/yb-admin/#prepare-replication-slots-for-transactional-ddl):

    ```sh
    ./bin/yb-admin \
        --master_addresses <master-addresses> \
        prepare_replication_slots_for_transactional_ddl
    ```

    The command converts each paused slot to implicit publication detection. It also marks every slot that uses periodic publication detection and isn't paused, or whose barrier has expired, as unusable, and lists it as skipped. You must drop such a slot and [re-snapshot](../../additional-features/change-data-capture/using-logical-replication/upgrade-connector/#when-a-re-snapshot-is-required). The connector fails to start streaming from an unusable slot with the following error:

    ```output
    Replication slot <slot-name> is unusable with transactional DDL replication, as it wasn't paused for conversion to an implicit slot. Create a new replication slot
    ```

    If the command reports a YB-Master that it can't reach, fix the YB-Master and run the command again. It is safe to run the command more than once.

1. Start the connector. It resumes streaming from the barrier time.

1. After the connector has caught up, [revert the flags](#raise-the-retention-flags) you raised to their original values.

    Don't revert the flags before the connector has caught up. Lowering `cdc_intent_retention_ms` too early can expire the slot.

### Roll back the upgrade

To roll back an upgrade after you have set a catalog barrier on a slot, do the following:

1. Stop the connector of each slot that has a catalog barrier.

    A connector started after the barrier was set doesn't stream changes committed after the barrier time until it is restarted.

1. While the YB-Masters still run the new version, release each of those slots using [release_replication_slot](../../admin/yb-admin/#release-replication-slot):

    ```sh
    ./bin/yb-admin \
        --master_addresses <master-addresses> \
        release_replication_slot <slot-name>
    ```

    ```output
    Released replication slot demo_slot
    ```

    The command removes the barrier and the pause, and the slot streams using periodic publication detection again. If the command fails, run it again.

1. [Roll back the upgrade](../upgrade-deployment/#b-rollback-phase).

1. Start the connectors.

1. After the connectors have caught up, [revert the flags](#raise-the-retention-flags) you raised to their original values.

You can also use `release_replication_slot` to resume streaming from a paused slot without converting it. If you release a slot after you finalize the upgrade, you can't convert it anymore, because a slot can't be paused after the upgrade is finalized. The next run of `prepare_replication_slots_for_transactional_ddl` marks the slot unusable, and you must drop it and re-snapshot.
