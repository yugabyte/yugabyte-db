---
title: Encryption in transit in YugabyteDB Anywhere
headerTitle: Encryption in transit
linkTitle: Encryption in transit
description: Use encryption in transit (TLS) to secure data traffic.
headcontent: Secure inter-node and application traffic
menu:
  stable_yugabyte-platform:
    parent: security
    identifier: enable-encryption-in-transit
    weight: 40
type: indexpage
showRightNav: true
---

{{< page-finder/head text="Encryption in transit" subtle="across different products">}}
  {{< page-finder/list icon="/icons/database-hover.svg" text="YugabyteDB" url="../../../secure/tls-encryption/" >}}
  {{< page-finder/list icon="/icons/server-hover.svg" text="YugabyteDB Anywhere" current="" >}}
  {{< page-finder/list icon="/icons/cloud-hover.svg" text="YugabyteDB Aeon" url="/stable/yugabyte-cloud/cloud-secure-clusters/cloud-authentication/" >}}
{{< /page-finder/head >}}

YugabyteDB Anywhere allows you to protect data in transit by using the following:

- Node-to-Node TLS to encrypt inter-node communication between YB-Master and YB-TServer nodes.
- Client-to-Node TLS to encrypt communication between a universe and clients. This includes applications, shells (ysqlsh, ycqlsh, psql, and so on), and other tools, using the YSQL and YCQL APIs.

## Manage certificates

YugabyteDB Anywhere supports the following certificates for encryption in transit:

- [Self-signed certificates created and managed by YugabyteDB Anywhere](auto-certificate/). YugabyteDB Anywhere can automatically create self-signed certificates and copy them to universe nodes.
- [Custom self-signed certificates](add-certificate-self/). Create and upload your own self-signed certificates for use with universes.
- [CA certificates](add-certificate-ca/). For on-premises universes, you can upload your own CA certificates. You must manually copy the certificates to universe nodes.
- [Hashicorp vault](add-certificate-hashicorp/).
- [Kubernetes cert-manager](add-certificate-kubernetes/). You can use cert-manager to manage certificates for Kubernetes universes.

## Rotate certificates

YugabyteDB Anywhere automatically alerts you 30 days before the expiry of any certificate. You can view the time to expiry of certificates by navigating to your universe **Health** tab.

You must rotate (refresh) TLS certificates before they expire to avoid service interruption.

{{<lead link="rotate-certificates/">}}
For information on rotating certificates, refer to [Rotate certificates](rotate-certificates/).
{{</lead>}}

## Enable encryption in transit

You enable Node-to-Node and Client-to-Node encryption in transit when you [create a universe](../../create-deployments/create-universes-wizard/).

To enable and disable encryption in transit for an existing universe, navigate to the universe and do the following:

1. {{<tags/ui/new>}} Click **Settings > Security**, and under **Encryption in Transit** click **Edit**.

    {{<tags/ui/classic>}} Click **Actions > More > Edit Security > Encryption in-Transit**.

    This displays the **Manage encryption in transit** dialog.

1. Enable or disable the **Enable encryption in transit for this Universe** option.
1. Click **Apply**.

### Enforce TLS versions

As TLS 1.0 and 1.1 are no longer accepted by PCI compliance, and considering significant vulnerabilities around these versions of the protocol, it is recommended that you migrate to TLS 1.2 or later versions.

You can set the TLS version for node-to-node and client-node communication. To enforce TLS 1.2, add the following flag for YB-TServer:

```shell
ssl_protocols = tls12
```

To enforce the minimum TLS version of 1.2, you need to specify all available subsequent versions for YB-TServer, as follows:

```shell
ssl_protocols = tls12,tls13
```

By default, PostgreSQL uses a default minimum version for TLS of v1.2, as set using the [ssl_min_protocol_version](https://www.postgresql.org/docs/15/runtime-config-connection.html#GUC-SSL-MIN-PROTOCOL-VERSION) configuration parameter.

As the `ssl_protocols` setting does not propagate to PostgreSQL, if you specify a different minimum TLS version for Master and TServer, you should update the `ssl_min_protocol_version` parameter. For example:

```sh
--ysql_pg_conf_csv="ssl_min_protocol_version='TLSv1.3'"
```

## Node exporter

Starting in YugabyteDB Anywhere v2026.2.0.0, node_exporter serves its metrics over HTTPS when the universe uses node-to-node encryption. It uses the node's server certificate and key, requires TLS 1.2 or later, and keeps its port (9300 unless the provider sets another node exporter port). Earlier releases served node_exporter over HTTP on every universe.

The exporter runs as a user-level systemd unit of the `yugabyte` user. The unit file is `.config/systemd/user/node_exporter.service` in the `yugabyte` user's home directory (not root's home directory, if you look for it as root or with sudo), and the install directory is `<yb_home>/node_exporter`. Earlier releases ran a root-level unit as the `prometheus` user from `/opt/prometheus`.

A universe serves HTTPS when all of the following are true:

- Node-to-node encryption is on.
- The universe runtime configuration `yb.node_exporter.tls.enabled` is `true` (the default). Set it to `false` on one universe, or at global scope, to keep node_exporter on HTTP. Refer to [Manage runtime configuration settings](../../administer-yugabyte-platform/manage-runtime-config/).
- Every node runs the user-level unit.

YugabyteDB Anywhere checks these conditions when it creates a universe, when a reprovision or VM image upgrade covers every node, when it turns node-to-node encryption on or off, and when an edit replaces every node. It then switches every node at once. If a node fails to switch, it switches the others back and the task fails. Prometheus scrape targets follow the switch, as does the OpenTelemetry collector when metrics export is configured.

Nodes that YugabyteDB Anywhere v2026.2.0.0 provisions (public cloud, and on-premises with passwordless sudo), and nodes prepared using [node-agent-provision.sh](../../prepare/server-nodes-software/software-on-prem/), get the user-level unit. A universe you create from these nodes, with node-to-node encryption on, serves node_exporter over HTTPS from the start. Kubernetes universes running YugabyteDB v2026.2.0.0 or later serve node_exporter over HTTPS through the node_exporter sidecar when node-to-node encryption is on. The sidecar is controlled by the `yb.kubernetes.node_exporter.enabled` runtime configuration (default `true`). Existing pods change at their next Helm operation, such as a Kubernetes overrides edit.

Upgrading YugabyteDB Anywhere does not move node_exporter. Existing nodes stay on the root-level unit and keep serving HTTP.

To serve HTTPS on an existing universe, move every node during a low-traffic period. node_exporter keeps serving HTTP until every node is on the user-level unit, and then YugabyteDB Anywhere switches every node at once. Before you start, add an HTTPS scrape of node_exporter next to the existing HTTP scrape, and drop the HTTP scrape only after the universe has switched. Refer to [Scrape metrics from universe nodes](../../alerts-monitoring/prometheus-custom/prometheus-scrape/). Use one of the following:

- **Reprovision Universe Nodes**, for public cloud universes and for on-premises universes with passwordless sudo that YugabyteDB Anywhere provisioned. The universe switches at the end of a run that covers every node. A **Selected node** run moves only that node and doesn't switch the universe. This action fails its precheck on a node that runs a user-level node agent. Use the script procedure for that node. Refer to [Reprovision universe nodes](../../manage-deployments/reprovision-nodes/).
- **VM image upgrade** on public cloud. The universe switches after every node has been re-provisioned. Refer to [Upgrade Linux version](../../manage-deployments/upgrade-nodes-csp/).
- An edit that replaces every node, such as an instance type change that is not a [smart resize](../../scale-deployments/edit-universe/#smart-resize). The universe switches to HTTPS after the old nodes are removed.
- **Manually provisioned nodes, and nodes with a user-level node agent.** Re-running `node-agent-provision.sh` moves node_exporter to the user-level unit. It does not switch the universe to HTTPS. YugabyteDB Anywhere switches when it next sets the scheme: turn node-to-node encryption off and on, or replace every node. On a node that is in a universe, follow [Re-provision nodes of an existing universe](../../prepare/server-nodes-software/software-on-prem/#re-provision-nodes-of-an-existing-universe-non-sudo-on-premises), one node at a time. A root run stops root-level YB-Master, YB-TServer, and YB Controller units and does not start them again.

Turning node-to-node encryption on switches node_exporter to HTTPS when the other conditions hold. Turning it off switches node_exporter back to HTTP. [Certificate rotation](rotate-certificates/) doesn't restart node_exporter; the exporter reads the new certificate on the next TLS connection.

A node you add to a universe that serves HTTPS is configured with HTTPS.

For on-premises, [Release Instance](../../manage-deployments/remove-nodes/#release-node-instance) follows removing a node and returns the virtual machine to the provider's free pool. Release deletes the node certificate. If YugabyteDB Anywhere provisioned the node, it also removes the node_exporter directory and unit. If you provisioned the node manually, node_exporter stays installed, so YugabyteDB Anywhere clears its TLS configuration and restarts it on HTTP. The exporter would not start while that configuration still named the deleted certificate. The next universe the node joins sets HTTP or HTTPS again when the node is configured.

YugabyteDB Anywhere raises an alert while any node that should be on HTTPS is still on the root-level unit, and another alert for free on-premises nodes that still have that unit. Refer to [Alert policy templates](../../alerts-monitoring/alert-policy-templates/).

## Trust store

Add certificates to the YugabyteDB Anywhere Trust Store to validate connections from other services.

{{<lead link="trust-store/">}}
See [Trust store](trust-store/)
{{</lead>}}

## Learn more

- [Securing YugabyteDB: Server-to-Server Encryption in Transit](https://www.yugabyte.com/blog/yugabytedb-server-to-server-encryption/)
- [Securing YugabyteDB: SQL Client-to-Server Encryption in Transit](https://www.yugabyte.com/blog/securing-yugabytedb-client-to-server-encryption/)
- [Securing YugabyteDB: CQL Client-to-Server Encryption in Transit](https://www.yugabyte.com/blog/securing-yugabytedb-part-3-cql-client-server-encryption-transit/)
