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
rightNav:
  hideH4: true
---

Starting in v2026.2, logical replication supports [transactional DDL](../../additional-features/change-data-capture/using-logical-replication/advanced-topic/#transactional-ddl). To stream DDLs and publication changes made in transaction blocks, a replication slot reads them from the system catalog. Replication slots created before v2026.2 must be prepared for this while upgrading YugabyteDB to v2026.2 or later. The steps depend on how the slot detects publication changes:

- Slots created in v2026.1 use [implicit publication detection](../../additional-features/change-data-capture/using-logical-replication/advanced-topic/#implicit-publication). See [Prepare slots that use implicit publication detection](#prepare-slots-that-use-implicit-publication-detection).
- Slots created before v2026.1 use [periodic publication detection](../../additional-features/change-data-capture/using-logical-replication/advanced-topic/#periodic-publication). They must be converted to implicit publication detection, which requires pausing them after all nodes run the new version, but before you finalize the upgrade. See [Convert slots that use periodic publication detection](#convert-slots-that-use-periodic-publication-detection).

{{< warning title="Important" >}}
A slot that uses periodic publication detection and isn't paused before you finalize the upgrade becomes unusable, and you must drop it and [re-snapshot](../../additional-features/change-data-capture/using-logical-replication/upgrade-connector/#when-a-re-snapshot-is-required).
{{< /warning >}}

To check which kind a slot is, run `yb-admin list_change_data_streams`. The stream of a slot that uses implicit publication detection has `detect_publication_changes_implicitly: true`:

```output
streams {
  stream_id: "3cc3262efd27cbbcc347334e2db6a76a"
  ...
  cdcsdk_ysql_replication_slot_name: "demo_slot"
  detect_publication_changes_implicitly: true
  ...
}
```

You don't need these steps for gRPC streams, or for slots created in v2026.2 or later.

Until a slot is prepared, the connector fails to start streaming from it after the upgrade is finalized, with an error similar to the following:

```output
Replication slot <slot-name> lacks the catalog tables used to decode transactional DDL. Stop its consumer and run 'yb-admin prepare_replication_slots_for_transactional_ddl <slot-name>'
```

The following steps use [yb-admin](../../admin/yb-admin/) and [yb-ts-cli](../../admin/yb-ts-cli/). Run yb-admin with `--master_addresses <master-addresses>`, the comma-separated list of YB-Master hosts and ports.

### Raise the retention flags

The connector is stopped during the following steps, and must resume before the slot expires. Before you stop the connector, raise the following flags to at least 24 hours (86400 seconds):

| Server | Flags |
| :--- | :--- |
| All YB-Masters | `cdc_wal_retention_time_secs`, `cdc_intent_retention_ms`, `log_min_seconds_to_retain`, `cdc_min_replicated_index_considered_stale_secs_master` |
| All YB-TServers | `cdc_wal_retention_time_secs`, `cdc_intent_retention_ms` |

Set the flags at runtime using `yb-ts-cli set_flag`, and also in the flags configuration of each server so that the values survive the remaining restarts of the upgrade. Raise `cdc_wal_retention_time_secs` before `cdc_intent_retention_ms`, because `cdc_intent_retention_ms` can't exceed `cdc_wal_retention_time_secs * 1000`.

For example, on a YB-TServer:

```sh
./bin/yb-ts-cli --server_address=<tserverIpAddress:tserverPort> set_flag cdc_wal_retention_time_secs 86400
./bin/yb-ts-cli --server_address=<tserverIpAddress:tserverPort> set_flag cdc_intent_retention_ms 86400000
```

### Prepare slots that use implicit publication detection

1. Upgrade YB-Masters and YB-TServers to the new version as described in [Upgrade YugabyteDB](../upgrade-deployment/).

1. [Raise the retention flags](#raise-the-retention-flags).

1. Stop the connector.

1. [Finalize the upgrade](../upgrade-deployment/#a-finalize-phase).

1. Prepare the replication slots:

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

    If the command reports a YB-Master that it can't reach, fix the YB-Master and run the command again. It is safe to run the command more than once.

1. Start the connector.

1. After the connector has caught up, revert the flags you raised to their original values. Revert `cdc_intent_retention_ms` before `cdc_wal_retention_time_secs`.

### Convert slots that use periodic publication detection

To convert a slot to implicit publication detection, you set a catalog barrier on the slot, let the connector stream every change up to the barrier, and pause the slot. After you finalize the upgrade, `prepare_replication_slots_for_transactional_ddl` converts the paused slot, and the connector resumes from the barrier.

If you have slots of both kinds, perform steps 1 to 7 for each slot that uses periodic publication detection, and stop the connectors of slots that use implicit publication detection before you finalize the upgrade. A single run of `prepare_replication_slots_for_transactional_ddl` handles both kinds of slots.

1. Upgrade YB-Masters and YB-TServers to the new version as described in [Upgrade YugabyteDB](../upgrade-deployment/), but don't finalize the upgrade.

    Perform the following steps only after all YB-Masters and YB-TServers run the new version. Don't create replication slots from this point until the upgrade is finalized.

1. [Raise the retention flags](#raise-the-retention-flags).

1. Stop the connector.

1. Set a catalog barrier on the slot:

    ```sh
    ./bin/yb-admin \
        --master_addresses <master-addresses> \
        set_replication_slot_catalog_barrier <slot-name>
    ```

    The command prints the barrier time. Note it down.

1. Pause the slot:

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

1. While the pause command waits, start the connector.

    The connector streams the changes committed up to the barrier time, and nothing after it, so its lag grows until you resume it after the upgrade. After the connector has acknowledged every change up to the barrier time, the slot's restart time moves to the barrier time within 60 seconds, and the pause completes.

1. After the pause completes, stop the connector.

    Pausing a slot doesn't stop a connector that is already streaming from it.

1. [Finalize the upgrade](../upgrade-deployment/#a-finalize-phase).

1. Within 24 hours (the value of `cdc_intent_retention_ms` that you set) of setting the catalog barrier, prepare the replication slots:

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

1. After the connector has caught up, revert the flags you raised to their original values. Revert `cdc_intent_retention_ms` before `cdc_wal_retention_time_secs`.

    Don't revert the flags before the connector has caught up. Lowering `cdc_intent_retention_ms` too early can expire the slot.

#### Roll back the upgrade

To roll back an upgrade after you have set a catalog barrier on a slot, do the following:

1. Stop the connector of each slot that has a catalog barrier.

    A connector started after the barrier was set doesn't stream changes committed after the barrier time until it is restarted.

1. While the YB-Masters still run the new version, release each of those slots:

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

1. After the connectors have caught up, revert the flags you raised to their original values. Revert `cdc_intent_retention_ms` before `cdc_wal_retention_time_secs`.

You can also use `release_replication_slot` to resume streaming from a paused slot without converting it.
