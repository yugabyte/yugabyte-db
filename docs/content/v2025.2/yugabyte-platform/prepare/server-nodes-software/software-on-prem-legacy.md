---
title: On-premises provisioning
headerTitle: On-premises provisioning
linkTitle: On-premises provisioning
description: Choose privileged or non-privileged access before preparing on-premises database nodes.
headContent: Choose how YugabyteDB Anywhere accesses on-premises nodes
aliases:
  - /v2025.2/yugabyte-platform/prepare/server-nodes-software/software-on-prem-assist/
menu:
  v2025.2_yugabyte-platform:
    identifier: on-prem-provisioning
    parent: server-nodes-software
    weight: 20
type: docs
---

## Choose access

YugabyteDB Anywhere does not create the VMs for an on-premises provider. You create them, then prepare them for YugabyteDB. What you do next depends on whether you give YugabyteDB Anywhere SSH access to those VMs.

| Access | Who prepares the node | [Provider settings](../../../configure-yugabyte-platform/on-premises/) |
| :--- | :--- | :--- |
| [Non-privileged](../software-on-prem/) | You run `node-agent-provision.sh` on each VM. The script can create the on-premises provider configuration and add the node. | **SSH Key Pairs** empty. **Manually Provision Nodes** on. |
| [Privileged](../software-on-prem-auto/) | You create the on-premises provider configuration. YugabyteDB Anywhere signs in and provisions the VMs when you add them. | SSH user and private key set. **Manually Provision Nodes** off. |

Give YugabyteDB Anywhere SSH access when you want it to provision and manage the nodes. When you can't grant YugabyteDB Anywhere SSH permissions for the VMs, use the provisioning script.

An on-premises provider configuration created by the script has the **Manually Provision Nodes** setting _on_. In v2025.2.8.0 and later, the script does not change a privileged provider: if **Manually Provision Nodes** is off, the script stops.

To prepare a node yourself, without using the script and without giving YugabyteDB Anywhere SSH access, follow [Prepare nodes yourself](../software-on-prem-manual/). Use that path when you have your own automation for managing your nodes. Otherwise, for a provider with no SSH access, use the provisioning script.

You can upgrade YugabyteDB Anywhere without changing your provisioning method. Universes already using privileged access, the provisioning script, or hand preparation keep working. Refer to [Prepare to upgrade](../../../upgrade/prepare-to-upgrade/).

## Best practices

When you create the VMs, create at least two virtual disks: one as the boot disk, and another for data and logs.
