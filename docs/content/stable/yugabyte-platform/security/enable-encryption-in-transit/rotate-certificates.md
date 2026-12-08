---
title: Rotate certificates on YugabyteDB Anywhere
headerTitle: Rotate certificates
linkTitle: Rotate certificates
description: Rotate certificates on YugabyteDB Anywhere.
headcontent: Rotate certificates used by a universe
menu:
  stable_yugabyte-platform:
    parent: enable-encryption-in-transit
    identifier: rotate-certificates
    weight: 30
type: docs
---

YugabyteDB Anywhere will alert you 30 days before the expiry of any certificates. You can view the time to expiry of certificates by navigating to your universe **Health** tab.

You must rotate (refresh) TLS certificates before they expire to avoid service interruption. This can include the following certificates:

- Root and server certificates used for node-to-node TLS encryption.

- Root certificate used for client-to-node TLS encryption.

- Custom CA certificate.

Rotating a node server certificate doesn't restart node_exporter. When the universe serves node_exporter over HTTPS, the exporter reads the certificate again on the next TLS connection. Refer to [Node exporter](../#node-exporter).

If you are using [automatically generated universe certificates](../auto-certificate/), you must still rotate the certificate; YugabyteDB Anywhere can generate new certificates for you.

If you are using your own certificates, before rotating certificates, ensure that you have added the new certificates to YugabyteDB Anywhere. Refer to [Add certificates](../add-certificate-self/).

If you are using Kubertnetes cert-manager, certificate renewal is handled automatically by cert-manager before expiry. For information on rotating and managing certificates using cert-manager, refer to [Rotate certificates in cert-manager](../add-certificate-kubernetes/#rotate-certificates-in-cert-manager).

Rotating the CA certificate on the source universe with xCluster Replication causes replication to pause. You should [restart replication](../../../create-deployments/xcluster-replication/xcluster-replication-setup/#restart-replication) after completing the CA certificate rotation on the source universe.

## Enable or disable encryption in transit

You can enable or disable:

- encryption in transit for the universe
- node-to-node encryption in transit
- client-to-node encryption in transit

This requires a simultaneous restart of all nodes, resulting in some downtime.

To enable or disable encryption in transit, navigate to the universe and do the following:

1. {{<tags/ui/new>}} Click **Settings > Security**, and under **Encryption in Transit** click **Edit**.

    {{<tags/ui/classic>}} Click **Actions > More > Edit Security > Encryption in-Transit**.

    This displays the **Manage encryption in transit** dialog.

1. Set the **Enable encryption in transit for this Universe** option.

1. On the **Certificate Authority** tab, set the **Enable Node to Node Encryption** and **Enable Client to Node Encryption** options.

    You can also opt to use the same certificate for both. (Note that in Kubernetes deployments, you must use the same certificate for both.)

1. Select the root certificate(s) to use.

    If your certificate is not listed, ensure you have [added the certificate](../add-certificate-ca/) to YugabyteDB Anywhere.

    To have YugabyteDB Anywhere generate a new self-signed CA certificate [automatically](../auto-certificate/), use the default **Root Certificate** setting of **Create New Certificate**.

1. Click **Apply**.

YugabyteDB Anywhere restarts the universe.

## Rotate certificates

The following instructions assume that Encryption in transit is already [enabled](#enable-or-disable-encryption-in-transit) on the universe.

**Node-to-node certificates**

If your node-to-node root certificate has expired, rotation requires a simultaneous restart of all nodes, resulting in some downtime.

If the certificate has not expired:

- If the universe was created using YugabyteDB Anywhere v2.16.5 and earlier (or any version prior to v2025.2 on Kubernetes), then the rotation requires a restart, which can be done in a rolling manner with no downtime. You can opt to not perform a rolling update to update all nodes at the same time, but this will result in downtime.
- If the universe was created using YugabyteDB Anywhere v2.16.6 (v2025.2 on Kubernetes) or later, then the rotation can be done without a restart.

**Client-to-node certificates**

If the universe was created using YugabyteDB Anywhere v2.16.5 and earlier (or any version prior to v2025.2 on Kubernetes), then the rotation requires a restart. This can be done in a rolling manner with no downtime, regardless of whether the client-to-node certificates are expired or not expired.

If the universe was created using YugabyteDB Anywhere v2.16.6 (v2025.2 on Kubernetes) or later, then the rotation can be done without a restart.

If you change your client-to-node root certificate, be sure to update your clients and applications to use the new certificate. Refer to [Download the universe certificate](../../../create-deployments/connect-to-universe/#download-the-universe-certificate).

{{< warning title="Client-to-node encryption" >}}
For universes with _only_ client-to-node encryption enabled, when rotating certificates, a restart is required; choose either the rolling or concurrent restart options. Do not use the **Apply all changes which do not require a restart immediately** option (which is selected by default) in this configuration.
{{< /warning >}}

### Rotate server certificates

To rotate server (node) certificates for a universe, navigate to the universe and do the following:

1. {{<tags/ui/new>}} Click **Settings > Security**, and under **Encryption in Transit** click **Edit**.

    {{<tags/ui/classic>}} Click **Actions > More > Edit Security > Encryption in-Transit**.

    This displays the **Manage encryption in transit** dialog.

1. On the **Server Certificate** tab, select the **Rotate Node-to-Node Server Certificate** and **Rotate Client-to-Node Server Certificate** options as appropriate.

1. Click **Select Upgrade Option and Apply**.

1. Choose how to perform the certificate rotation:

    - Using a rolling restart; you can choose the delay between node upgrades
    - Using a concurrent restart
    - If available, using a hot certificate reload with no restart (**Apply all changes which do not require a restart immediately**).

1. Click **Apply**.

### Rotate root certificates

To rotate root certificates for a universe, navigate to the universe and do the following:

1. {{<tags/ui/new>}} Click **Settings > Security**, and under **Encryption in Transit** click **Edit**.

    {{<tags/ui/classic>}} Click **Actions > More > Edit Security > Encryption in-Transit**.

    This displays the **Manage encryption in transit** dialog.

1. On the **Certificate Authority** tab, select the new root certificate(s).

    If your certificate is not listed, ensure you have [added the certificate](../add-certificate-ca/) to YugabyteDB Anywhere.

    To have YugabyteDB Anywhere generate a new self-signed CA certificate [automatically](../auto-certificate/), _clear_ the root certificate field.

    Note that when you rotate the root certificate, the server certificates are automatically rotated.

1. Click **Select Upgrade Option and Apply**.

1. Choose how to perform the certificate rotation:

    - Using a rolling restart; you can choose the delay between node upgrades
    - Using a concurrent restart
    - If available, using a hot certificate reload with no restart (**Apply all changes which do not require a restart immediately**).

1. Click **Apply**.

### Node agent certificates

By default, node agent uses a YugabyteDB Anywhere-generated self-signed root CA certificate to encrypt communication with YugabyteDB Anywhere. Node agent also supports (in v2026.1.3.0 and later) [self-signed](../add-certificate-self/) and, for on-premises providers only, [CA-signed](../add-certificate-ca/) certificates. (cert-manager and Hashicorp vault are not supported for node agent. This does not apply to Kubernetes.)

To keep node agent on a custom certificate across reinstalls (for example, OS image upgrade or reprovision), [enable node-to-node encryption in transit](#enable-or-disable-encryption-in-transit) and set the **Use Universe Certificates in Node Agent Installation** Provider Runtime Configuration option (config key `yb.node_agent.use_universe_certificates_on_install`) to true. Refer to [Manage runtime configuration settings](../../../administer-yugabyte-platform/manage-runtime-config/). YugabyteDB Anywhere then uses the universe's node-to-node certificate for node agent installs it triggers.

Additionally, for on-premises universes using the provisioning script to provision nodes (without privileged access), set the `certificate_name` option in the provisioning script configuration file to that same node-to-node certificate's name so the initial install matches. Otherwise, the custom certificate is used only until a later reinstall. (If you do not set `certificate_name` (the default), the system uses the self-generated certificate.) For information on provisioning nodes for on-premises providers, refer to [Automatic provisioning without privileged access](../../../prepare/server-nodes-software/software-on-prem/#modify-the-configuration-file).

For existing universes, to update universe nodes to use the certificate, do the following:

1. Navigate to your universe and select **Actions > More > Update Node Agent Certificate**.
1. Choose whether to update all nodes or a selected node.
1. To use a custom certificate instead of the automatically managed one (the default), choose **Use custom certificate** and select the certificate.
1. Click **Update Node Agent Certificate**.
