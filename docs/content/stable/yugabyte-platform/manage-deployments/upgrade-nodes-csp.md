---
title: Apply operating system upgrades and patches to cloud provider universe nodes
headerTitle: Patch and upgrade the Linux operating system
linkTitle: Patch Linux OS
description: Apply operating system upgrades and patches to cloud provider universe nodes.
headcontent: Apply operating system upgrades and patches to universe nodes
menu:
  stable_yugabyte-platform:
    identifier: upgrade-nodes-1-csp
    parent: manage-deployments
    weight: 10
type: docs
---

<ul class="nav nav-tabs-alt nav-tabs-yb">
  <li >
    <a href="../upgrade-nodes-csp/" class="nav-link active">
      <i class="fa-solid fa-cloud"></i>
      Public Cloud
    </a>
  </li>

  <li >
    <a href="../upgrade-nodes/" class="nav-link">
      <i class="fa-solid fa-building"></i>
      On-premises
    </a>
  </li>

<!--  <li>
    <a href="../kubernetes/" class="nav-link">
      <i class="fa-regular fa-dharmachakra" aria-hidden="true"></i>
      Kubernetes
    </a>
  </li>
-->
</ul>

You can apply operating system patches and upgrades to running universes on AWS, GCP, Azure, and OCI.

Upgrades are performed via a rolling update, where one node in the universe is taken offline, patched, and restarted before updating the next. The universe continues to serve traffic during this process, however the upgrade can impact performance, and no other universe operation can run until the task finishes. For best results, do the following:

- Perform upgrades during low traffic periods to reduce the impact of rolling updates.
- Avoid performing upgrades during scheduled backups.

The following applies starting in v2026.2.0.0. On OCI, YugabyteDB Anywhere either replaces the boot volume on each existing node or replaces the nodes. See [Upgrade an OCI universe](#upgrade-an-oci-universe).

## Prerequisites

If your universe uses a Linux version managed by YugabyteDB Anywhere, updated images are automatically added to the provider.

If your universe uses a custom Linux version and you want to upgrade to a new custom version, you must first add the updated custom Linux version to the universe provider configuration. Refer to [Create cloud provider configuration](../../configure-yugabyte-platform/aws/). Add a new Linux version for each image change. Don't edit a Linux version that a universe is already using.

Before patching or upgrading the operating system, verify that the Linux version image that you intend to use can successfully run on a standalone virtual machine (VM) with the same instance type as the nodes you are patching. You can do this by creating a new VM with the same instance type as your universe and using the selected Linux version for the boot disk and verifying that the VM boots successfully.

Starting in v2026.2.0.0, for an OCI universe, the target Linux version also has to meet the following requirements:

- On first boot, the image must authorize the SSH public key that OCI places in the instance metadata. Images from OCI already do this. After an in-place upgrade, YugabyteDB Anywhere reconnects to the node using the universe's existing SSH key.
- For a node replacement onto an OCI Marketplace image, the [OCI compartment](../../configure-yugabyte-platform/oci/#cloud-info) where YugabyteDB Anywhere creates the universe's instances is subscribed to that exact image version. Accept the image terms in the OCI Console. A subscription to an earlier version of the same listing doesn't cover the target version, and YugabyteDB Anywhere doesn't accept the terms for you.

<!-- QUESTION: Does the exact-version subscription rule apply to AlmaLinux Partner Image Catalog listings as well as OCI Marketplace listings? -->

{{< warning title="Azure SSH user restriction" >}}

For Azure deployments, changing the SSH user from the original image bundle is currently not supported and will cause VM image upgrade to fail. Ensure that the SSH user configured in your new image bundle matches the user of the existing image bundle in the Azure provider.

{{< /warning >}}

## Upgrade Linux version

To apply an operating system patch or upgrade, do the following:

1. Navigate to your universe, click **Actions**, and choose **Upgrade Linux Version**.

1. Select the target version.

    <!-- QUESTION: The procedure used to let you pick a different Linux version for a read replica. The dialog has one Target Version, and on OCI that version is applied to every cluster, including read replicas. Confirm the per-replica control is gone for AWS, GCP, and Azure as well, and that one target is correct when the primary and the read replica currently use different versions. -->

1. Set **Rolling Restart Delay Between Servers (secs)**.

    (Not applicable for node replacement on OCI, see [Upgrade an OCI universe](#upgrade-an-oci-universe).)

1. Optionally click **Run Pre-check Only**.

    <!-- QUESTION: Run Pre-check Only is on the shared dialog for every cloud except an OCI node replacement. Confirm the pre-check is meaningful on AWS, GCP, and Azure, or this step should say OCI only. -->

1. Click **Upgrade**.

When finished, you can confirm all nodes in the universe are running correctly in YugabyteDB Anywhere by navigating to the universe **Nodes** tab.

## Upgrade an OCI universe

The following applies starting in v2026.2.0.0. OCI Linux upgrades are performed using the following methods, depending on the current image and the target image, in every region where the universe has nodes.

<!-- QUESTION: The source note lists a 2026.1.4 backport as TBA. These sections are qualified as starting in v2026.2.0.0. Confirm that a 2026.1 backport should not be documented yet. -->

### Run an in-place upgrade

In-place upgrades are used when both images are Oracle platform images, such as Oracle Linux, or custom images built from platform images.

YugabyteDB Anywhere replaces each node's boot volume with one built from the target image, one node at a time. The instance, its private IP, its node name, and its data volumes stay the same. The new boot volume keeps the previous boot volume's size and encryption key.

To upgrade in-place, do the following:

1. Navigate to your universe, click **Actions**, and choose **Upgrade Linux Version**.

1. Select the target version.

1. Set **Rolling Restart Delay Between Servers (secs)**.

1. Optionally click **Run Pre-check Only**. The pre-check stops before any node is changed when either image is Marketplace-based, or when YugabyteDB Anywhere can't tell whether the image is Marketplace-based.

1. Click **Upgrade**.

YugabyteDB Anywhere stops the database processes and the instance, replaces the boot volume, starts the instance, re-provisions the operating system, and validates the node. After every node succeeds, it records the new Linux version and deletes the old boot volumes.

You can't change the operating system family in place (for example, from AlmaLinux to Ubuntu). OCI rejects a boot volume replacement onto a different operating system.

<!-- QUESTION: Can a node replacement change the operating system family? The source note says the phase 1 limitation "OS migration is not supported" no longer applies, except for an in-place change of OS family. -->

If a replacement fails, OCI returns that instance to its previous boot volume. The old boot volumes are kept until the upgrade completes, so the node can be recovered. Retrying the task skips nodes that already finished, and doesn't replace a boot volume that OCI has already replaced.

<!-- QUESTION: The API flag forceVMImageUpgrade re-images a node that is already on the target image. It is not documented. Say if support wants it documented. -->

### Replace the nodes

Node replacement is used when the current image or the target image is an OCI Marketplace image, or a custom image built from one.

YugabyteDB Anywhere creates a new instance from the target image for each node, moves the data onto it, and removes the old node. The new nodes have new private IP addresses and names. The task is an Edit Universe task. **Rolling Restart Delay** and **Run Pre-check Only** aren't available for node replacement.

<!-- QUESTION: Are YBA-managed AlmaLinux OS 9 Partner Image Catalog images Marketplace images? If they are, a default OCI universe always takes the node-replacement path, and that should be the first sentence of this section and of the OCI provider page. -->

Before a node replacement, update anything that uses a node IP address or node name, such as client connection settings, load balancers, firewall rules, and monitoring.

<!-- QUESTION: When the provider has a DNS Zone OCID, does YugabyteDB Anywhere update the A records during the node replacement and delete the records for the old node names? -->

To upgrade using node replacement, do the following:

1. Navigate to your universe, click **Actions**, and choose **Upgrade Linux Version**.

1. Select the target version.

    If node replacement is required, YugabyteDB Anywhere warns that every node is replaced by a new instance with a new IP address and name.

1. Click **Upgrade**.

The [OCI compartment](../../configure-yugabyte-platform/oci/#cloud-info) where YugabyteDB Anywhere creates the universe's instances must already be subscribed to that exact Marketplace image version. Accept the image terms in the OCI Console. The upgrade fails when it creates the first new node if that compartment isn't subscribed.

### Images added before v2026.2

YugabyteDB Anywhere determines whether to perform in-place or node replacement upgrades based on whether the current and target images are OCI Marketplace or Oracle platform images. YugabyteDB Anywhere determines the image type when you add or edit the Linux version. Linux versions saved prior to v2026.2 may not include this information.

If you attempt to perform an upgrade using a Linux version that doesn't include this information, YugabyteDB Anywhere displays a warning and looks the image up in OCI:

- _The image is a Marketplace image_. If OCI reports an OCI Marketplace image, or a custom image built from one, YugabyteDB Anywhere saves that result on the Linux version, and stops the task. No node is changed. Choose **Upgrade Linux Version** again to perform a [node replacement](#replace-the-nodes).

- _The image is an Oracle platform image_. If OCI reports an Oracle platform image, or a custom image that isn't built from a Marketplace image, YugabyteDB Anywhere saves that result. Click **Upgrade** to continue the [in-place upgrade](#run-an-in-place-upgrade), or **Run Pre-check Only** to save the result without changing any node.

- _OCI can't identify the image_. YugabyteDB Anywhere can't tell whether the image is a Marketplace image, so it saves nothing and stops the task. No node is changed.

    If the provider credentials can't read the image, or OCI couldn't be reached due to a temporary issue, you can try **Upgrade Linux Version** again.

    If a base image was deleted, OCI can't answer, and any later attempt will fail. Add a new Linux version from an image OCI can still describe. Set the universe runtime configuration `yb.oci.allow_boot_volume_replace_for_marketplace_based_images` to `true` only when the saved record of that image is wrong or missing. That setting skips this check. Refer to [Manage runtime configuration settings](../../administer-yugabyte-platform/manage-runtime-config/).

<!-- QUESTION: The page now matches the runtime-flag description: set the flag only when the saved record of that image is wrong or missing. The Upgrade Linux Version dialog still says to set it when you have verified the images are eligible for an in-place upgrade. Confirm the page should keep the flag description. -->
