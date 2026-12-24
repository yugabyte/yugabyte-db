---
title: TA-PLAT-24496
headerTitle: YugabyteDB Anywhere operations may fail with RDSEED errors on x86_64 hosts
description: On busy or shared x86_64 hosts, YugabyteDB Anywhere and Performance Advisor operations can fail with "RDSEED persistently failed to produce entropy".
headcontent: 18 December 2026
type: docs
showRightNav: true
cascade:
  unversioned: true
menu:
  stable_releases:
    identifier: ta-plat-24496
    weight: 1
rightNav:
  hideH2: true
---

|          Product           |  Affected Versions  |  Related Issues   | Fixed In |
| :------------------------- | :------------------ | :---------------- | :------- |
| {{<product "yba">}} | {{<release "2025.1" "yba">}}, {{<release "2025.2" "yba">}}, {{<release "2026.1" "yba">}} (x86_64 only) | PLAT-24496 | Not yet available |

## Description

On x86_64 hosts, YugabyteDB Anywhere (YBA) and the bundled Performance Advisor (PA) Collector use BouncyCastle native code that seeds random numbers from the CPU's RDSEED instruction. On busy or shared hosts, RDSEED can fail to return entropy. When this happens, the operation fails and YBA or the PA Collector logs the following error:

```output
RDSEED persistently failed to produce entropy
```

Look for this error in `application.log` (YBA) or `perf-advisor.log` (PA Collector).

ARM (aarch64) hosts are not affected.

## Mitigation

Configure BouncyCastle to use its Java implementation, seeded from `/dev/urandom`, instead of the native RDSEED code. Apply the workaround before you upgrade to an affected release. It persists across YBA restarts and upgrades.

When you upgrade to a release that includes the fix for PLAT-24496, remove the workaround as part of that upgrade ([YBA Installer](#remove-the-workaround-yba-installer) or [Kubernetes](#remove-the-workaround-kubernetes)).

Applying the workaround restarts YBA and the PA Collector. The YBA UI and API are unavailable for a short time; universes keep running.

### YBA Installer

#### Apply the workaround

If YBA has [high availability](../../../yugabyte-platform/administer-yugabyte-platform/high-availability/) enabled, apply the workaround on each YBA instance.

To apply the workaround, do the following:

1. Create the security properties file and the systemd drop-ins for YBA and the PA Collector:

    ```sh
    sudo bash <<'EOF'
    echo 'securerandom.strongAlgorithms=NativePRNGNonBlocking:SUN' > /etc/yb-entropy.security
    for svc in yb-platform yb-perf-advisor; do
      mkdir -p /etc/systemd/system/$svc.service.d
      printf '%s\n' '[Service]' 'Environment="JAVA_TOOL_OPTIONS=-Dorg.bouncycastle.native.cpu_variant=java -Djava.security.properties=/etc/yb-entropy.security"' > /etc/systemd/system/$svc.service.d/entropy.conf
    done
    EOF
    ```

    For a non-root installation, put the drop-ins in `~/.config/systemd/user/<service>.service.d/` and use `systemctl --user` in the following steps.

1. Do one of the following:

    - For a new installation, run `sudo ./yba-ctl install` as usual.
    - For an existing installation, restart YBA and the PA Collector:

        ```sh
        sudo systemctl daemon-reload && sudo systemctl restart yb-platform yb-perf-advisor
        ```

    - To upgrade to an affected release, run `sudo ./yba-ctl upgrade` as usual after you apply the workaround. The files stay in place across upgrades.

1. Verify that the setting is applied:

    ```sh
    for s in yb-platform yb-perf-advisor; do
      echo "$s: $(sudo cat /proc/$(systemctl show -p MainPID --value $s)/environ 2>/dev/null | tr '\0' '\n' | grep '^JAVA_TOOL_OPTIONS=')"
    done
    ```

    You should see a `JAVA_TOOL_OPTIONS` line for each service. (v2025.1 has no PA Collector, so the `yb-perf-advisor` line is empty.) Check that no new RDSEED errors appear in `application.log` or `perf-advisor.log`.

#### Remove the workaround (YBA Installer)

Before you run `yba-ctl upgrade` to a release with the fix, remove the files:

```sh
sudo rm -f /etc/systemd/system/yb-platform.service.d/entropy.conf \
  /etc/systemd/system/yb-perf-advisor.service.d/entropy.conf \
  /etc/yb-entropy.security && sudo systemctl daemon-reload
```

For a non-root installation, delete `~/.config/systemd/user/yb-platform.service.d/entropy.conf` and `~/.config/systemd/user/yb-perf-advisor.service.d/entropy.conf`, and run `systemctl --user daemon-reload`.

### Kubernetes

#### Apply the workaround

To apply the workaround, do the following:

1. Create a ConfigMap in the YBA namespace. If the namespace doesn't exist, create it first using `kubectl create namespace <yba-namespace>`.

    ```sh
    NS=<yba-namespace>
    kubectl -n "$NS" create configmap yba-entropy \
      --from-literal=entropy.security='securerandom.strongAlgorithms=NativePRNGNonBlocking:SUN'
    ```

1. Add the following to your yugaware values file. If the file already has `extraEnv`, `extraVolumes`, or `extraVolumeMounts`, add the entries to those lists.

    ```yaml
    yugaware:
      extraEnv:
        - name: JAVA_OPTS
          value: "-Dorg.bouncycastle.native.cpu_variant=java -Djava.security.properties=/opt/yba-entropy/entropy.security"
      extraVolumes:
        - name: yba-entropy
          configMap:
            name: yba-entropy
      extraVolumeMounts:
        - name: yba-entropy
          mountPath: /opt/yba-entropy
          readOnly: true
    perf-advisor-chart:
      image:
        perfAdvisor:
          tag: '1.6.0-b20'
    ```

    Include the `perf-advisor-chart` section only if the chart's PA Collector tag is 1.6.0 or 1.9.0. Set the tag to `1.6.0-b20` or `1.9.0-b18` respectively. Earlier PA Collector versions are not affected. To see the chart's tag, run the following command:

    ```sh
    helm show values yugabytedb/yugaware --version <chart-version> | grep -A1 'perfAdvisor:$'
    ```

1. Do one of the following:

    - For a new installation, run `helm install` as usual with the values file.
    - For an existing installation, run `helm upgrade` with the same chart version and the full values file. The YBA and PA Collector pods restart.
    - To upgrade to an affected release, keep the entries in the values file and pass it to `helm upgrade`. Check the target chart's PA Collector tag as in step 2, and set or remove the `perf-advisor-chart` section to match.

1. Verify that the setting is applied:

    ```sh
    kubectl -n "$NS" exec <release>-yugaware-0 -c yugaware -- \
      sh -c 'cat /proc/[0-9]*/cmdline | tr "\0" "\n" | grep "[c]pu_variant=java"'
    kubectl -n "$NS" get pods -o jsonpath='{..image}' | tr ' ' '\n' | grep yb-troubleshoot-platform
    ```

    The first command should print `-Dorg.bouncycastle.native.cpu_variant=java`. If it prints nothing, the workaround is not applied. The second command shows the PA Collector image tag.

#### Remove the workaround (Kubernetes)

To remove the workaround, do the following:

1. Delete the `JAVA_OPTS`, `yba-entropy`, and `perf-advisor-chart` entries from the values file.
1. Run `helm upgrade` to the release with the fix, using that values file.
1. When the new pods are running, delete the ConfigMap:

    ```sh
    kubectl -n "$NS" delete configmap yba-entropy
    ```
