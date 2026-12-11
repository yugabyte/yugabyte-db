---
title: PostgreSQL 18 upgrade for YugabyteDB Anywhere
headerTitle: PostgreSQL 18 upgrade
linkTitle: PostgreSQL 18 upgrade
description: How the PostgreSQL database bundled with YugabyteDB Anywhere is upgraded to PostgreSQL 18, and how to prepare for it.
headcontent: Prepare for the automatic upgrade of the YugabyteDB Anywhere database
menu:
  stable_yugabyte-platform:
    identifier: upgrade-yba-postgres
    parent: upgrade
    weight: 81
type: docs
---

YugabyteDB Anywhere v2026.2 bundles PostgreSQL 18, replacing PostgreSQL 14, which reached end of life in November 2026. When you upgrade YugabyteDB Anywhere, the existing database is migrated in place using `pg_upgrade`. The migration runs automatically, and there's no setting to turn it on or off.

The migration requires no manual steps, but you should back up YugabyteDB Anywhere and check free disk space first.

## What is migrated

| Installation | From | To |
| :----------- | :--- | :- |
| Kubernetes (`yugaware` chart) | PostgreSQL 14 | PostgreSQL 18.7 |
| OpenShift (`yugaware-openshift` chart or `openshift.values.yaml`) | Red Hat PostgreSQL 13 | Red Hat PostgreSQL 18 |
| YBA Installer, bundled PostgreSQL | PostgreSQL 14 | PostgreSQL 18.7 |

The following are not migrated:

- An external PostgreSQL database (`postgres.external.host` on Kubernetes, `postgres.useExisting` with YBA Installer).
- YugabyteDB used as the YugabyteDB Anywhere database.

## Before you upgrade

- **Back up YugabyteDB Anywhere**, and keep the backup off the YugabyteDB Anywhere host or pod. See [Back up and restore YugabyteDB Anywhere](../../administer-yugabyte-platform/back-up-restore-yba/). On Kubernetes, also take a VolumeSnapshot of the `yugaware-storage` PVC if your storage class supports it.
- **Check free disk space.**
  - Kubernetes: the PVC needs free space of at least 1.4 times the size of the PostgreSQL data. The migration checks this and stops before writing anything if there isn't enough space.
  - YBA Installer: you need free space for a second copy of the database plus the pre-upgrade backup. The installer's standard 25 GB free-space check doesn't account for the size of the database.
- **Plan for downtime.** The upgrade copies the database and rebuilds its indexes, so downtime grows with the size of the database. To measure it, rehearse the upgrade on a copy of your YugabyteDB Anywhere restored from a backup.
- **Air-gapped Kubernetes:** before upgrading, mirror the following images to your registry. For an image listed without a tag, use the tag set in the chart's values for your release. See [Helm values](#helm-values).
  - The migration image, `quay.io/yugabyte/yba-postgres-upgrade:pg-18-b1`
  - The PostgreSQL image, [`quay.io/yugabyte/hardened-postgres:18.7`](https://quay.io/repository/yugabyte/hardened-postgres)
  - The Prometheus image, [`quay.io/yugabyte/hardened-prometheus`](https://quay.io/repository/yugabyte/hardened-prometheus)
  - If you use Performance Advisor, [`quay.io/yugabyte/yb-troubleshoot-platform`](https://quay.io/repository/yugabyte/yb-troubleshoot-platform)
- **OpenShift:** the release's service account needs `get` on `pods` and `create` on `pods/exec` in the namespace. The `yugabyte-management` Role grants these, but `openshift.values.yaml` sets `rbac.create: false`, so grant them before upgrading.
- **YBA Installer with FIPS:** set `postgres.install.password` in `yba-ctl.yml`. The installer uses it to re-hash the install user's MD5 password as SCRAM-SHA-256.

## Upgrade on Kubernetes and OpenShift

Upgrade YugabyteDB Anywhere using Helm with the new chart and your existing values, as described in [Upgrade YugabyteDB Anywhere on Kubernetes](../upgrade-yp-kubernetes/). No new values are needed.

When the pod restarts, the `pg-major-upgrade` init container migrates the data, and then PostgreSQL 18 starts on it. Later restarts skip the migration.

On the `yugaware-storage` volume, the data moves from `postgres_data_14/pgdata` (`postgres_data_13/userdata` on OpenShift) to `postgres_data_18/pgdata`. The old directory is deleted when the migration succeeds.

In the following commands, replace `<namespace>` with the namespace of YugabyteDB Anywhere and `<release>` with its Helm release name.

To check free space before upgrading, run the following commands. On OpenShift, use `/var/lib/pgsql/data/userdata` and `/var/lib/pgsql/data`.

```sh
kubectl -n <namespace> exec <release>-yugaware-0 -c postgres -- du -sh /var/lib/postgresql/data/pgdata
kubectl -n <namespace> exec <release>-yugaware-0 -c postgres -- df -h /var/lib/postgresql/data
```

To follow the migration during the upgrade:

```sh
kubectl -n <namespace> logs <release>-yugaware-0 -c pg-major-upgrade -f
```

A successful migration logs output similar to the following:

```output
[yba-pg-upgrade] migrating 14 -> 18 (14.x -> 18.x)
[yba-pg-upgrade] rebuilding all indexes (collation safety)
[yba-pg-upgrade] deleted postgres_data_14
[yba-pg-upgrade] migration 14 -> 18 complete. Run 'vacuumdb --all --analyze-in-stages --missing-stats-only' once the new server is up.
```

You don't need to run `vacuumdb` yourself. The `pg-upkeep` init container gathers the missing planner statistics on the next start.

## Upgrade with YBA Installer

Run `yba-ctl upgrade` from the new release's package, as described in [Upgrade YugabyteDB Anywhere using YBA Installer](../upgrade-yp-installer/). With automatic rollback on (the default), YBA Installer backs up YugabyteDB Anywhere first.

In the following paths, `<installRoot>` is the YBA Installer installation root (`installRoot` in `yba-ctl.yml`; by default, `/opt/yugabyte` for a sudo installation, or the user's home directory for a non-sudo installation).

YBA Installer creates a PostgreSQL 18 cluster in `<installRoot>/data/postgres-18`, checks the running PostgreSQL 14 with `pg_upgrade --check`, stops it, and runs `pg_upgrade`. After restarting the services, it gathers planner statistics with `vacuumdb` and waits for YugabyteDB Anywhere to be ready.

The PostgreSQL 14 cluster in `<installRoot>/data/postgres` is left unchanged, and the next `yba-ctl upgrade` removes it.

If a step fails, YBA Installer rolls back to the previous version and restores the pre-upgrade backup.

## Verify the upgrade

After the upgrade, check that YugabyteDB Anywhere starts, existing users can sign in, and your universes are listed. Then check the database:

- **Kubernetes:** the `pg-major-upgrade` log ends with `migration 14 -> 18 complete`, `SHOW server_version` returns 18.x, and `/var/lib/postgresql/data/.yba-migration-done` exists in the `postgres` container. Also check the `pg-upkeep` init container log.
- **YBA Installer:** `SHOW server_version` returns 18.7, `SHOW data_directory` returns `<installRoot>/data/postgres-18`, and `yba-ctl.log` contains `Upgrading postgres data from`.

For example, on a YBA Installer installation with the default install root:

```sh
sudo yba-ctl status
sudo -u yugabyte /opt/yugabyte/software/active/pgsql/bin/psql -h /opt/yugabyte/data/pgsql/run/postgresql -p 5432 -U postgres -d yugaware -c 'SHOW server_version' -c 'SHOW data_directory'
```

## Roll back

Whether you can roll back to the previous version of YugabyteDB Anywhere depends on your installation type and on whether the PostgreSQL migration completed.

{{< tabpane text=true >}}

{{% tab header="Kubernetes and OpenShift" lang="k8s" %}}

On Kubernetes and OpenShift installations:

- If the migration fails before it completes, the PostgreSQL 14 data (PostgreSQL 13 on OpenShift) is untouched. Fix the error reported in the `pg-major-upgrade` init container log and restart the pod, or use `helm rollback` to return to the previous Helm revision.
- After the migration completes, the PostgreSQL 14 data (PostgreSQL 13 on OpenShift) is deleted. Don't use `helm rollback` to return to a chart from before PostgreSQL 18, because YugabyteDB Anywhere would start on an empty database. To return to the previous version, restore a YugabyteDB Anywhere backup into an installation of the previous version, or restore the VolumeSnapshot of the `yugaware-storage` PVC that you took before upgrading.

{{% /tab %}}

{{% tab header="YBA Installer" lang="installer" %}}

On YBA Installer installations:

- If the upgrade fails, YBA Installer rolls back to the previous version automatically. Keep automatic rollback on (`yba-ctl upgrade --rollback`, which defaults to true).
- After a successful upgrade, there's no rollback command. The PostgreSQL 14 data stays in `<installRoot>/data/postgres` until the next upgrade, but it doesn't contain anything written after the upgrade. To return to the previous version, restore a YugabyteDB Anywhere backup into an installation of the previous version.

{{% /tab %}}

{{< /tabpane >}}

## Troubleshoot

The following errors can occur while the YugabyteDB Anywhere database is migrated to PostgreSQL 18, with their causes and how to resolve them.

{{< tabpane text=true >}}

{{% tab header="Kubernetes and OpenShift" lang="k8s" %}}

On Kubernetes and OpenShift installations, the `pg-major-upgrade` init container reports the following errors in its log. In the messages, `X`, `Y`, `A`, `B`, `<N>`, `<M>`, and `<dir>` stand for values from your installation.

| Error | Cause and action |
| :---- | :--------------- |
| `insufficient space: need <N>B, have <M>B free. Nothing was written.` | Expand the PVC or free space, then restart the pod. |
| `cannot read <dir> (owner uid X, this container runs as uid Y)` | The pod runs as a different UID than the owner of the data, for example after a `runAsUser` change. Run the pod as the UID that owns the data. |
| `found two live clusters (A and B) - refusing to guess` | A leftover PostgreSQL data directory is on the volume. Find out which one is live before removing anything. |
| `on-disk major X is newer than target 18 - downgrades are not supported` | The chart is older than the data. Use a chart that bundles PostgreSQL major version X or later. |
| `pg_upgrade failed; its reports are kept in .../pg_upgrade_logs/pg_upgrade_output.d` | Fix the issues named in the reports (they're also printed in the container log), and restart the pod. The PostgreSQL 14 data is untouched, and the migration starts over. |
| `postgres_data_14 holds a cluster created after the migration to 18` | Usually a `helm rollback` to a chart from before PostgreSQL 18 created a new, empty PostgreSQL 14 cluster. YugabyteDB Anywhere's data is in `postgres_data_18`. Check that the stray cluster holds nothing you need, remove it, and upgrade again. |

{{% /tab %}}

{{% tab header="YBA Installer" lang="installer" %}}

On YBA Installer installations, `yba-ctl upgrade` reports the following PostgreSQL upgrade errors in `yba-ctl.log`.

| Error | Cause and action |
| :---- | :--------------- |
| `pg_upgrade failed` | Details are in `<installRoot>/data/postgres-18/pg_upgrade_output.d`, which the next upgrade attempt clears. With automatic rollback on, the installation is already back on the previous version. |
| `unable to vacuum postgres stats after upgrade` | A warning only. Run `vacuumdb --all --analyze-in-stages --missing-stats-only` as the YugabyteDB Anywhere service user. |

{{% /tab %}}

{{< /tabpane >}}

## Helm values

The default values work for most installations. Set the following values only in the cases described.

| Value | When to set it |
| :---- | :------------- |
| `image.postgresUpgrade` | If your cluster can't pull images from `quay.io`, for example because it's air-gapped, mirror the migration image to your registry and set its `registry`, `name`, and `tag` here, or set `image.commonRegistry`. Default: `quay.io/yugabyte/yba-postgres-upgrade:pg-18-b1`. |
| `image.postgres.majorVersion` | If the tag of your PostgreSQL image isn't a version, such as a mirror tag like `prod`, set this to the PostgreSQL major version of the image (`18`). By default, this value is empty and the chart reads the major version from the tag (`18.7`, `18`, and `18-alpine` all give 18). |
| `initContainers.pgMajorUpgrade.resources` | If your namespace has resource quotas, or the default resources don't suit the size of your database, set the resources for the `pg-major-upgrade` init container. Default requests: 0.5 CPU and 500Mi memory. |
| `initContainers.pgUpkeep.resources` | If your namespace has resource quotas, or the default resources don't suit the size of your database, set the resources for the `pg-upkeep` init container. Default requests: 0.5 CPU and 500Mi memory. |
