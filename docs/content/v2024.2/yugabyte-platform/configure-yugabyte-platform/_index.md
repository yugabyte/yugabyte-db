---
title: Create provider configurations
headerTitle: Create provider configurations
linkTitle: Create providers
description: Create provider configurations for deploying YugabyteDB universes.
menu:
  v2024.2_yugabyte-platform:
    parent: yugabytedb-anywhere
    identifier: configure-yugabyte-platform
    weight: 620
    params:
      classes: separator
      hideLink: true
type: indexpage
---

After installing YugabyteDB Anywhere, the next step is to create provider configurations.

A provider configuration describes your cloud environment (such as its security group, regions and availability zones, NTP server, SSH credentials for connecting to VMs for provisioning, the Linux disk image to be used for configuring the nodes, and so on). The provider configuration is used as an input when deploying a universe, and can be reused for many universes.

{{<lead link="../yba-overview/#provider-configurations">}}
Not sure what type of provider to use? Refer to [Provider configurations](../yba-overview/#provider-configurations).
{{</lead>}}

Before you can deploy universes using YugabyteDB Anywhere, you must create a provider configuration.

| To&nbsp;Deploy&nbsp;universes&nbsp;to | Create&nbsp;provider | Description |
| :--- | :--- | :--- |
| Private cloud<br>Bare metal, racks<br>Cloud provider (you create the VMs) | [On-premises](on-premises/) | Deploy universes to your own infrastructure, or to cloud providers where you create the VMs yourself.<br>Give YBA SSH access and it provisions the nodes, or prepare the nodes with the provisioning script and leave SSH unset. Refer to [On-premises provisioning](../prepare/server-nodes-software/software-on-prem-legacy/). |
| Cloud provider (full SSH permissions) | [AWS](aws/)<br>[GCP](gcp/)<br>[Azure](azure/) | Deploy universes to cloud providers with full automation.<br>Provides maximum automation. |
| Kubernetes | [Kubernetes](kubernetes/)<br>[VMware Tanzu](vmware-tanzu/)<br>[OpenShift](openshift/) | Deploy universes on Kubernetes. |
