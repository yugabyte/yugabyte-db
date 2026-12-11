---
title: FAQs about YugabyteDB Anywhere
headerTitle: YugabyteDB Anywhere FAQ
linkTitle: YugabyteDB Anywhere FAQ
description: Answers to common questions about YugabyteDB Anywhere.
aliases:
  - /stable/faq/enterprise-edition/
menu:
  stable_faq:
    identifier: faq-yugabyte-platform
    parent: faq
    weight: 20
type: docs
unversioned: true
rightNav:
  hideH3: true
  hideH4: true
---

## YugabyteDB Anywhere

### What is YugabyteDB Anywhere?

YugabyteDB Anywhere (previously known as Yugabyte Platform and YugaWare) is a private database-as-a-service, used to create and manage YugabyteDB universes and clusters. YugabyteDB Anywhere can be used to deploy YugabyteDB in any public or private cloud.

You deploy and manage your YugabyteDB universes using the YugabyteDB Anywhere UI.

{{<lead link="../../yugabyte-platform/yba-overview/">}}
Introduction to YugabyteDB Anywhere
{{</lead>}}

### How do I report a security vulnerability?

Follow the steps in the [vulnerability disclosure policy](/stable/secure/vulnerability-disclosure-policy/) to report a vulnerability to our security team. The policy outlines our commitments to you when you disclose a potential vulnerability, the reporting process, and how Yugabyte will respond.

## Installation

### How does YugabyteDB Anywhere installation work?

YugabyteDB Anywhere first needs to be installed on a machine. The next step is to configure YugabyteDB Anywhere to work with public and/or private clouds. In the case of public clouds, YugabyteDB Anywhere spawns the machines to orchestrate bringing up the data platform. In the case of private clouds, you add the nodes you want to be a part of the data platform into YugabyteDB Anywhere.

You install YugabyteDB Anywhere using a standalone installer that you download from Yugabyte.

YugabyteDB Anywhere distributes and installs YugabyteDB on the hosts identified to run the data nodes. Because the YugabyteDB software is already packaged into existing artifacts, the data node does not require any Internet connectivity.

{{<lead link="../../yugabyte-platform/install-yugabyte-platform/">}}
Install YugabyteDB Anywhere
{{</lead>}}

### What are the OS requirements and permissions to run YugabyteDB Anywhere?

For a list of operating systems supported by YugabyteDB Anywhere, see [Operating system support](../../reference/configuration/operating-systems/). YugabyteDB Anywhere doesn't support ARM architectures (but can be used to deploy universes to ARM-based nodes).

YugabyteDB Anywhere also requires the following:

- Connectivity to the Internet, either directly or via an HTTP proxy.
- The following ports open on the platform host: 443 (HTTPS access to the YugabyteDB Anywhere UI), 9090 (Prometheus metrics); and the ability to connect from the YugabyteDB Anywhere host to all YugabyteDB data nodes.
- Attached disk storage (such as persistent EBS volumes on AWS).
- A YugabyteDB Anywhere license file from Yugabyte Support.

{{<lead link="../../yugabyte-platform/prepare/networking/">}}
For a complete list of networking requirements, see [Networking](../../yugabyte-platform/prepare/networking/).
{{</lead>}}

{{<lead link="../../yugabyte-platform/prepare/server-yba/">}}
For a complete list of hardware and software prerequisites, see [Prerequisites](../../yugabyte-platform/prepare/server-yba/).
{{</lead>}}

## Data nodes

### What are the requirements to run YugabyteDB data nodes?

{{<lead link="../../yugabyte-platform/prepare/server-nodes-hardware/">}}
For hardware prerequisites for YugabyteDB data nodes, refer to [Hardware prerequisites](../../yugabyte-platform/prepare/server-nodes-hardware/).
{{</lead>}}

{{<lead link="../../yugabyte-platform/prepare/server-nodes-software/">}}
For software prerequisites for YugabyteDB data nodes, refer to [Software prerequisites](../../yugabyte-platform/prepare/server-nodes-software/).
{{</lead>}}

### How does the YugabyteDB Anywhere UI interact with YugabyteDB data nodes?

YugabyteDB Anywhere communicates with nodes using a service installed on each node called the [YugabyteDB Anywhere node agent](#what-is-a-node-agent). The node agent is an RPC service, allowing YugabyteDB Anywhere to interact with data nodes without the need for SSH.

For universes deployed using earlier versions of YugabyteDB Anywhere (that is, prior to the introduction of node agent), YugabyteDB Anywhere creates a passwordless SSH connection to interact with the data nodes.

### Can I access the database machines that get spawned in public clouds?

Yes, you have access to all machines spawned by YugabyteDB Anywhere. YugabyteDB Anywhere runs on your machine in your region/data center.

If you have configured YugabyteDB Anywhere to work with any public cloud (such as AWS or GCP), it will spawn YugabyteDB nodes using your credentials. These machines run in your account, but are created and managed by YugabyteDB Anywhere on your behalf. You can log on to these machines any time. The YugabyteDB Anywhere UI additionally displays metrics per node and per universe.

### How many machines do I need to try out YugabyteDB Anywhere against my load?

You need the following:

- One server to install YugabyteDB Anywhere on.
- A minimum number of servers for the data nodes as determined by the [replication factor](../../architecture/key-concepts/#replication-factor-rf) (RF). For example, one server for RF=1, and 3 servers in case of RF=3.
- A server to run the load tests on.

Typically, you can saturate a database server (or three in case of RF=3) with just one large enough test machine running a synthetic load tester that has a light usage pattern. YugabyteDB ships with some synthetic load-testers, which can simulate a few different workloads. For example, one load tester simulates a time series or IoT-style workload and another does a stock-ticker like workload. But if you have a load tester that emulates your planned usage pattern, you can use that.

### Can I control the properties (such as VPC, IOPS, tenancy, and so on) of the machines YugabyteDB Anywhere spins up?

Yes, you can control what YugabyteDB Anywhere is spinning up. For example:

- You can choose if YugabyteDB Anywhere should spawn a new VPC with peering to the VPC on which application servers are running (to isolate the database machines into a separate VPC) AWS, or ask it to reuse an existing VPC.

- You can choose dedicated IOPS EBS drives on AWS and specify the number of dedicated IOPS you need.

YugabyteDB Anywhere also allows creating these machines out of band and importing them as an on-premises install.

## Node agent

### What is a node agent?

Node agent is an RPC service running on a YugabyteDB node, and is used to manage communication between YugabyteDB Anywhere and the nodes in universes. It includes the following functions:

- Invoke shell commands directly on the remote host, similar to running commands over SSH. Like SSH, the agent also does shell-login such that any previous command modifying the environment in the resource files (for example, `~/.bashrc`) gets reflected in the subsequent command.
- Additionally, for on-premises (manually provisioned nodes) deployments, node agent also functions as a utility to run preflight checks, and add node instances.

### How is node agent installed on a YugabyteDB node?

Installation depends on the type of [provider configuration](../../yugabyte-platform/yba-overview/#provider-configurations) you choose to use.

#### On-premises provider configuration

For on-premises providers, you create the VMs and install a supported Linux operating system and additional software (such as Python). See [Software requirements for nodes](../../yugabyte-platform/prepare/server-nodes-software/).

How node agent is installed depends on the access you give YugabyteDB Anywhere. Refer to [On-premises provisioning](/stable/yugabyte-platform/prepare/server-nodes-software/software-on-prem-legacy/).

- **Non-privileged.** You do not give YugabyteDB Anywhere SSH credentials. You download the node agent package to the VM and run `node-agent-provision.sh` as root or via sudo. The script prepares the node, installs node agent, and can create the provider with **Manually Provision Nodes** on. If that provider already exists with the option off, the script stops and leaves the provider unchanged. See [Automatic provisioning without privileged access](/stable/yugabyte-platform/prepare/server-nodes-software/software-on-prem/).

- **Privileged.** You give YugabyteDB Anywhere an SSH user with passwordless sudo (for example, `ec2-user` on an AWS EC2 instance) and leave **Manually Provision Nodes** off. YugabyteDB Anywhere provisions the node, including node agent, when you add the instance. See [Automatic provisioning with privileged access](/stable/yugabyte-platform/prepare/server-nodes-software/software-on-prem-auto/).

Operators who already automate node preparation, and will not run the script, install each component and node agent by hand. See [Prepare nodes yourself](/stable/yugabyte-platform/prepare/server-nodes-software/software-on-prem-manual/).

#### Public cloud provider configuration

For [public cloud providers](../../yugabyte-platform/yba-overview/#provider-configurations), node agents are automatically installed on each universe node during provisioning using SSH. After the node agent is installed, all the legacy SSH calls are replaced with node agent calls. Just like an SSH daemon, node agent is run as a root user to perform provisioning of the nodes. After node provisioning, you can revoke the SSH access, but it's recommended to retain access for debugging.

### Why does YugabyteDB Anywhere prompt for SSH details if the node agent is installed manually and can replace SSH?

The SSH fields on an on-premises provider configuration are how you grant privileged access. Fill them in, and leave **Manually Provision Nodes** off, when YugabyteDB Anywhere should sign in and provision the nodes. After node agent is installed, YugabyteDB Anywhere manages the node through node agent.

For non-privileged access, leave the SSH fields empty and turn **Manually Provision Nodes** on.

**Actions > Connect** on a universe node uses the SSH key stored in the provider. When the provider has no key, sign in with your own SSH client.

### What is registration and unregistration of node agent?

Node agent is a secure service that authenticates every remote call from YugabyteDB Anywhere. Registration is the process of:

- making YugabyteDB Anywhere aware of the node agent service; and
- establishing trust between the node agent and YugabyteDB Anywhere.

No provider-level details are needed for registration.

Unregistration is the process of removing the node agent entry from YugabyteDB Anywhere such that there is no further communication. In effect, unregistration makes YugabyteDB Anywhere and the node forget each other.

### Why does node agent installation ask for provider and other details when I install node agent myself?

Node agent is used to run preflight checks on the node during various day-0 and day-2 operations. These checks need information like the non-root user's home directory, expected port number for Prometheus Node Exporter, the NTP servers, and so on. These are attributes configured with a provider. As a result, to run these preflight checks the node agent needs to be configured to a provider in YugabyteDB Anywhere, and these details are needed to make the node agent aware of the YugabyteDB Anywhere provider which the node will become a part of.

### How do I move a node provisioned for one provider to a different provider?

In v2.18.6 and later, moving a node from one provider to another does not require unregistering the node agent, as node agents aren't linked to providers.

{{<lead link="../../yugabyte-platform/prepare/server-nodes-software/software-on-prem-manual/#reconfigure-a-node-agent">}}
To change the provider of a node, follow the procedure in [Reconfigure a node agent](../../yugabyte-platform/prepare/server-nodes-software/software-on-prem-manual/#reconfigure-a-node-agent).
{{</lead>}}

As long as the IP does not change, the node agent does not try to register again.

Note that first removing the node instance from the provider is very important, because after the provider configuration information changes in the configuration file as part of running the `config` command, the node agent will no longer be able to find the node to delete it, as the scope is always with the current provider and availability zone.

### How does a node agent perform preflight checks?

Prior to adding a node that you have provisioned as an instance to your provider, you run a preflight check to determine if the node satisfies the requirements for YugabyteDB.

A node agent does the following when the preflight check command is run:

1. Runs the [preflight_check](https://github.com/yugabyte/yugabyte-db/blob/master/managed/node-agent/resources/preflight_check.sh) script.
1. Collects the output and converts it to a well-formatted JSON payload.
1. Sends the payload to YugabyteDB Anywhere for validation. YugabyteDB Anywhere has preflight check threshold values defined in the [runtime configuration settings](../../yugabyte-platform/administer-yugabyte-platform/manage-runtime-config/) of the provider. The prefix path for the configuration key name is `yb.node_agent.preflight_checks`. The values can be changed if needed.

### How do I disable node agent?

In YugabyteDB Anywhere v2026.1.1.0 and later, you can't disable node agent. YugabyteDB Anywhere requires node agent on all universe nodes it manages (except universes deployed on Kubernetes), and uses node agent instead of SSH to communicate with those nodes. The `yb.node_agent.client.enabled` provider runtime configuration was removed in v2026.1.1.0.

In earlier versions, you can disable node agents for a provider's universes by setting the `yb.node_agent.client.enabled` [Provider Runtime Configuration](../../yugabyte-platform/administer-yugabyte-platform/manage-runtime-config/) to false. YugabyteDB Anywhere then uses SSH, with the credentials provided during provider creation, to communicate with universe nodes. Before you upgrade to v2026.1.1.0 or later, remove this override; otherwise, the upgrade precheck fails. See [Prepare to upgrade](../../yugabyte-platform/upgrade/prepare-to-upgrade/#node-agent).

### How do I change the node agent default port of 9070?

Set the `yb.node_agent.server.port` [Global Runtime Configuration](../../yugabyte-platform/administer-yugabyte-platform/manage-runtime-config/) to the new port (for example, 9071). This setting is global only; setting it for a provider has no effect. Only a Super Admin user can modify global runtime configuration settings.

The new port applies only to node agents that are installed or reinstalled after you make the change. Existing node agents continue to use the port they were installed with until you reinstall them.

To reinstall node agent on a node, navigate to the **Node Agents** list and click **Actions > Reinstall Node Agent** for the node. For on-premises nodes you provision using the node agent provisioning script, also set `node_agent_port` in the provisioning configuration file to the same port; see [Automatic provisioning without privileged access](../../yugabyte-platform/prepare/server-nodes-software/software-on-prem/). Make sure the new port is open between YugabyteDB Anywhere and the nodes; see [Networking requirements](../../yugabyte-platform/prepare/networking/).

`yb.node_agent.server.port` is an internal configuration key, and is not displayed on the **Runtime Configuration** page by default. To display it, set the `yb.runtime_conf_ui.tag_filter` global runtime configuration to include internal keys using the YugabyteDB Anywhere API. For example:

```sh
curl --request PUT 'https://<yba-address>/api/v1/customers/<customer-uuid>/runtime_config/00000000-0000-0000-0000-000000000000/key/yb.runtime_conf_ui.tag_filter' \
  --header 'X-AUTH-YW-API-TOKEN: <api-token>' \
  --header 'Content-Type: text/plain' \
  --data-raw '["PUBLIC", "INTERNAL"]'
```

Replace `<yba-address>` with your YugabyteDB Anywhere address, `<customer-uuid>` with your customer UUID, and `<api-token>` with your API token.

Alternatively, you can set `yb.node_agent.server.port` directly using the same API, replacing `yb.runtime_conf_ui.tag_filter` with `yb.node_agent.server.port` in the URL and passing the port number (for example, `9071`) as the data.

<!--
### Is it okay to manually edit the configuration file for node agent?

It is not recommended to do so because editing the file can interfere with the self-upgrade workflow. If it is a minor change, it is better to stop the node agent service first to keep YugabyteDB Anywhere away from starting the upgrade process.
-->

### How does YugabyteDB Anywhere determine that a node instance record maps to a node agent entry if they are not related?

YugabyteDB Anywhere uses the IP address to identify a node instance. The IP can be a DNS from YugabyteDB Anywhere v2.18.5 and later.

For YugabyteDB Anywhere versions 2.18.6 or 2.20.2, a bind address that defaults to the IP will be added in case a DNS is supplied and the node agent has to listen to a specific interface IP.

### How does YugabyteDB Anywhere clean up node agents?

For providers where node agents are installed automatically (that is, all providers except on-premises with manual provisioning), YugabyteDB Anywhere removes the node agent entry when it releases the node back to the node instances pool of the provider. You can choose to leave the node agent service running, but when the node is again re-used, the node agent is re-installed.
