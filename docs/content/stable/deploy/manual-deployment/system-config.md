---
title: System configuration
headerTitle: 1. System configuration
linkTitle: 1. System configuration
description: How to configure system parameters to get the YugabyteDB database cluster to run correctly.
menu:
  stable:
    identifier: deploy-manual-deployment-system-config
    parent: deploy-manual-deployment
    weight: 611
type: docs
---

Perform the following configuration on each node in the cluster:

1. Set up time synchronization.
1. Set ulimits.
1. Enable transparent hugepages.
1. Enable TCMalloc per-CPU caches.
1. Configure cgroups for multitenancy (optional).

Keep in mind that, although YugabyteDB is PostgreSQL compatible and runs a PostgreSQL process, it is not a PostgreSQL distribution. The PostgreSQL it runs doesn't need the same OS and system resources that open source PostgreSQL requires. For this reason, the kernel configuration requirements are different.

In particular, the main YugabyteDB process, the YB-TServer, is multi-threaded. As a result, you don't need to modify settings for shared memory and inter-process communication (IPC), because there is no inter-process communication or shared memory in a multi-threaded process model (all memory is shared by the same process).

## Set up time synchronization

YugabyteDB relies on clock synchronization to guarantee consistency in distributed transactions. chrony is the preferred NTP implementation for clock synchronization.

### Install chrony

To install chrony, run:

```sh
$ sudo yum install -y chrony
```

### Configure chrony

YugabyteDB shuts down a YB-TServer or YB-Master when it detects clock skew larger than `--max_clock_skew_usec` (500 ms by default). Configure chrony so that synchronization stays accurate, and so that it draws on time sources that are themselves highly available and accurate.

On cloud service providers, use the provider's link-local time service. On-premises, configure several independent sources in chrony, and spread them across availability zones or regions.

An example `chrony.conf` for an on-premises deployment with several time sources:

```
server ntp1.example.internal prefer iburst minpoll 4 maxpoll 4 maxdelay 0.1
server ntp2.example.internal prefer iburst minpoll 4 maxpoll 4 maxdelay 0.1
server ntp3.example.internal prefer iburst minpoll 4 maxpoll 4 maxdelay 0.1
server ntp4.example.internal prefer iburst minpoll 4 maxpoll 4 maxdelay 0.1

minsources 2
maxdistance 0.1
maxclockerror 50

logchange 0.1
logdir /var/log/chrony
log measurements statistics tracking

rtcsync

# Sources from DHCP arrive without the minpoll and maxpoll options above.
# sourcedir /run/chrony-dhcp
```

- `minpoll 4 maxpoll 4` fixes the polling interval at 16 seconds. This is required if you use [ClockBound](#configure-clockbound), and is recommended regardless.
- `minsources` defaults to 1, letting one source steer the clock while every other source disagrees. Use at least 2, and more if you have more sources.
- `maxdistance` defaults to 3 seconds, six times the default skew threshold, so it never rejects a source. Keep it well below `--max_clock_skew_usec`.
- Use time servers that smear leap seconds.

### Verify clock synchronization

Use `chronyc tracking` to check how closely the node follows its source:

```output
Reference ID    : C0A80A0B (ntp1.example.internal)
Stratum         : 3
System time     : 0.000000241 seconds fast of NTP time
Last offset     : -0.000001108 seconds
Residual freq   : +0.000 ppm
Root delay      : 0.000198441 seconds
Root dispersion : 0.000387219 seconds
Update interval : 16.0 seconds
Leap status     : Normal
```

In this example, Leap status is "Normal", the offsets are well under a millisecond, and Update interval matches the configured 16 seconds. The clock error , calculated as Root dispersion plus half of Root delay plus System time, is 0.49 ms. With ClockBound, clock error must also stay below `clockbound_clock_error_estimate_usec`.

The same fields on a node that is not synchronized closely enough:

```output
System time     : 0.087412663 seconds slow of NTP time
Residual freq   : -58.229 ppm
Root delay      : 0.000241883 seconds
Root dispersion : 0.104778310 seconds
Update interval : 1024.0 seconds
```

Clock error is now 192 ms, over a third of the default 500 ms skew threshold, and the residual frequency is implausible for a stable clock. The 1024-second update interval also shows that `maxpoll` is not taking effect, usually because sources are being loaded from `sourcedir`, `confdir`, or `include`.

Use `chronyc sources` to check the individual sources:

```output
MS Name/IP address         Stratum Poll Reach LastRx Last sample
===============================================================================
^* ntp1.example.internal         2   4   377     9   -142ns[ -160ns] +/-  412us
^+ ntp2.example.internal         2   4   377    12  +2891ns[+2874ns] +/-  438us
^x ntp3.example.internal         2   4   377     5   +487ms[ +487ms] +/- 6021us
^+ ntp4.example.internal         2   4   377     7  -1067ns[-1049ns] +/-  447us
```

`ntp1` is selected (`*`), and `ntp2` and `ntp4` are combined with it (`+`); all three are reachable (`Reach 377`, meaning the last eight polls succeeded) and agree to within microseconds.

`ntp3` is marked `x`: chrony has classified it as a falseticker because it disagrees with the other sources by 487 ms. Correct or replace it.

### Configure Precision Time Protocol

{{<tags/feature/tp>}} Precision Time Protocol (PTP) is a network protocol designed for highly accurate time synchronization across devices in a network. PTP provides microsecond-level accuracy. PTP relies on a PTP Hardware Clock (PHC), a dedicated physical clock device that enhances time synchronization accuracy.

Currently, PTP is only available for AWS. To check if your AWS instance supports PTP and PHC, see [AWS PTP Hardware Clock](https://docs.aws.amazon.com/AWSEC2/latest/UserGuide/configure-ec2-ntp.html#connect-to-the-ptp-hardware-clock).

Configure PTP using the `configure_ptp.sh` script in the bin directory of your YugabyteDB home directory as follows:

```sh
sudo bash ./bin/configure_ptp.sh
```

### Configure ClockBound

[ClockBound](https://github.com/aws/clock-bound) is an open source daemon that allows you to compare timestamps to determine order for events and transactions, independent of an instance's geographic location. ClockBound provides a strict interval in which the reference time (true time) exists.

Although optional, configuring ClockBound improves clock accuracy by several orders of magnitude. ClockBound requires chrony and can be used in conjunction with PTP.

ClockBound is supported on AWS and GCP. Azure is not supported.

{{< note title="YugabyteDB Anywhere" >}}
In YugabyteDB Anywhere, ClockBound is automatically configured during node provisioning. When deploying to AWS or GCP, the universe creation task sets the [time_source](../../../reference/configuration/yb-master/#time-source) flag to `clockbound`. ClockBound is not supported for Azure or Kubernetes in YugabyteDB Anywhere.
{{< /note >}}

Configure ClockBound using the `configure_clockbound.sh` script in the bin directory of your YugabyteDB home directory as follows:

```sh
sudo bash ./bin/configure_clockbound.sh
```

After configuring ClockBound, you must configure the YB-TServer and YB-Master servers with the `time_source=clockbound` flag.

If the ClockBound agent is configured with PTP, use a more aggressive clock error estimate such as `clockbound_clock_error_estimate_usec=100`.

#### Verify ClockBound configuration

Verify that ClockBound is configured properly using the following command:

```sh
systemctl status clockbound
```

A correctly configured ClockBound service reports no errors.  The following shows example output with PTP enabled:

```sh
● clockbound.service - ClockBound
     Loaded: loaded (/usr/lib/systemd/system/clockbound.service; enabled; preset: disabled)
     Active: active (running) since Wed 2024-10-16 23:49:38 UTC; 53s ago
   Main PID: 92765 (clockbound)
      Tasks: 3 (limit: 22143)
     Memory: 4.1M
        CPU: 18ms
     CGroup: /system.slice/clockbound.service
             └─92765 /usr/local/bin/clockbound --max-drift-rate 50 -r PHC0 -i eth0

Oct 16 23:49:38 ip-172-199-76-70.ec2.internal systemd[1]: Started ClockBound.
Oct 16 23:49:38 ip-172-199-76-70.ec2.internal clockbound[92765]: 2024-10-16T23:49:38.629593Z  INFO main ThreadId(01) /root/.cargo/registry/src/index.crates.io-6f17d22bba15001f/c>
Oct 16 23:49:38 ip-172-199-76-70.ec2.internal clockbound[92765]: 2024-10-16T23:49:38.629874Z  INFO ThreadId(02) /root/.cargo/registry/src/index.crates.io-6f17d22bba15001f/clock->
Oct 16 23:49:38 ip-172-199-76-70.ec2.internal clockbound[92765]: 2024-10-16T23:49:38.630045Z  INFO ThreadId(03) /root/.cargo/registry/src/index.crates.io-6f17d22bba15001f/clock->
```

## Set ulimits

In Linux, ulimit is used to limit and control the usage of system resources (threads, files, and network connections) on a per-process or per-user basis.

### Check ulimits

Run the following command to check the ulimit settings.

```sh
$ ulimit -a
```

The following settings are recommended when running YugabyteDB.

```output
core file size          (blocks, -c) unlimited
data seg size           (kbytes, -d) unlimited
scheduling priority             (-e) 0
file size               (blocks, -f) unlimited
pending signals                 (-i) 119934
max locked memory       (kbytes, -l) 64
max memory size         (kbytes, -m) unlimited
open files                      (-n) 1048576
pipe size            (512 bytes, -p) 8
POSIX message queues     (bytes, -q) 819200
real-time priority              (-r) 0
stack size              (kbytes, -s) 8192
cpu time               (seconds, -t) unlimited
max user processes              (-u) 64000
virtual memory          (kbytes, -v) unlimited
file locks                      (-x) unlimited
```

### Set system-wide ulimits

You can change values by substituting the `-n` option for any possible value in the output of `ulimit -a`. Issue a command in the following form to change a ulimit setting.

```sh
$ ulimit -n <value>
```

```output
-f (file size): unlimited
-t (cpu time): unlimited
-v (virtual memory): unlimited [1]
-l (locked-in-memory size): unlimited
-n (open files): 1048576
-m (memory size): unlimited [1] [2]
-u (processes/threads): 64000
```

{{< note title="Restart servers" >}}

If you change a ulimit setting on a node where the YB-Master and YB-TServer servers are already running, you must restart the servers for the new settings to take effect. Check the [yb-tserver.INFO](../start-masters/#verify-tserver-health) file to verify that the ulimits are applied. You can also check the `/proc/<process pid>` file to see the current settings.

{{< /note >}}

Changes made using ulimit may revert following a system restart depending on the system configuration. These settings should be applied permanently by adding the following in `/etc/security/limits.conf`:

```conf
*                -       core            unlimited
*                -       data            unlimited
*                -       fsize           unlimited
*                -       sigpending      119934
*                -       memlock         64
*                -       rss             unlimited
*                -       nofile          1048576
*                -       msgqueue        819200
*                -       stack           8192
*                -       cpu             unlimited
*                -       nproc           64000
*                -       locks           unlimited
```

On CentOS, `/etc/security/limits.d/20-nproc.conf` must also be configured to match.

```conf
*          soft    nproc     64000
```

After changing a ulimit setting in `/etc/security/limits.conf`, you will need to log out and back in. To update system processes, you may need to restart.

{{< note title="Using other distributions" >}}
If you're using a desktop-distribution, such as ubuntu-desktop, the preceding settings may not suffice. The operating system needs additional steps to change ulimit for GUI login.

In the case of ubuntu-desktop, in `/etc/systemd/user.conf` and `/etc/systemd/system.conf`, add `DefaultLimitNOFILE=1048576` at the end of file.

Something similar may be needed for other distributions.
{{< /note >}}

### Kernel settings

If running on a virtual machine, execute the following to tune kernel settings:

1. Configure the parameter `vm.swappiness` as follows:

    ```sh
    sudo bash -c 'sysctl vm.swappiness=0 >> /etc/sysctl.conf'
    ```

1. Setup path for core files as follows:

    ```sh
    sudo sysctl kernel.core_pattern=/home/yugabyte/cores/core_%p_%t_%E
    ```

1. Configure the parameter `vm.max_map_count` as follows:

    ```sh
    sudo sysctl -w vm.max_map_count=262144
    sudo bash -c 'sysctl vm.max_map_count=262144 >> /etc/sysctl.conf'
    ```

1. Validate the change as follows:

    ```sh
    sysctl vm.max_map_count
    ```

On all nodes, including bare metal, configure the parameter `vm.overcommit_memory` as follows:

```sh
sudo sysctl -w vm.overcommit_memory=1
sudo bash -c 'sysctl vm.overcommit_memory=1 >> /etc/sysctl.conf'
```

With `1`, the kernel doesn't refuse memory requests based on its estimate of free memory. If a node runs out of memory, the Linux OOM killer handles it.

{{< warning title="ARM nodes that use 64 KiB memory pages" >}}
Setting `vm.overcommit_memory=1` is especially important on ARM (aarch64) nodes whose Linux kernel uses 64 KiB memory pages and is older than version 5.2. With the default setting (`0`), these kernels can refuse a memory request while about 8% of the node's memory is still free or in the page cache, and the YugabyteDB process that made the request stops. This happens because, with transparent hugepages enabled, a kernel that uses 64 KiB pages keeps a much larger memory reserve.

This applies to:

- Red Hat Enterprise Linux 8 for ARM and distributions based on it, including AlmaLinux 8, Rocky Linux 8, CentOS Stream 8, and Oracle Linux 8 with the Red Hat Compatible Kernel. Their ARM kernel always uses 64 KiB pages.
- Any other kernel older than 5.2 that was built with 64 KiB pages.

Kernels 5.2 and later don't refuse requests this way, even with 64 KiB pages. This includes the optional `kernel-64k` kernel for Red Hat Enterprise Linux 9 and distributions based on it, the Unbreakable Enterprise Kernel Release 6 for ARM, and Ubuntu's `-64k` kernels.

To check a node, run `getconf PAGESIZE`, which prints `65536` on a kernel that uses 64 KiB pages, and `uname -r`, which prints the kernel version.
{{< /warning >}}

### Using systemd

If you're using [systemd](https://systemd.io/) to start the processes, and the ulimits are not propagated, add the ulimits in the `Service` section of the systemd configuration file:

```output
[Unit]
.....

[Service]
.....
ulimits options here

[Install]
.....
```

For more details, see the systemd example configuration for [yb-master.service](/code-samples/yb-master.service), and [yb-tserver.service](/code-samples/yb-tserver.service).

The mappings of ulimit options with values are:

Data type | ulimit equivalent | Value |
----------|-------------|-----|
Directive       | ulimit equivalent    | Value |
LimitCPU=       | ulimit -t            | infinity |
LimitFSIZE=     | ulimit -f            | infinity |
LimitDATA=      | ulimit -d            | infinity |
LimitSTACK=     | ulimit -s            | 8388608 |
LimitCORE=      | ulimit -c            | infinity |
LimitRSS=       | ulimit -m            | infinity |
LimitNOFILE=    | ulimit -n            | 1048576  |
LimitAS=        | ulimit -v            | infinity |
LimitNPROC=     | ulimit -u            | 64000  |
LimitMEMLOCK=   | ulimit -l            | 64 |
LimitLOCKS=     | ulimit -x            | infinity |
LimitSIGPENDING=| ulimit -i            | 119934 |
LimitMSGQUEUE=  | ulimit -q            | 819200 |
LimitNICE=      | ulimit -e            | 0 |
LimitRTPRIO=    | ulimit -r            | 0 |

If a ulimit is set to `unlimited`, set it to `infinity` in the systemd configuration file.

## Enable transparent hugepages

Transparent hugepages should be enabled for optimal performance. By default, they are enabled.

You can check with the following command:

```sh
$ cat /sys/kernel/mm/transparent_hugepage/enabled
```

You should see the following output:

```output
[always] madvise never
```

In addition, you should verify that transparent hugepages use the following settings:

```output
/sys/kernel/mm/transparent_hugepage/defrag:
    always defer [defer+madvise] madvise never

/sys/kernel/mm/transparent_hugepage/khugepaged/max_ptes_none:
    0
```

If any of these values are not set as shown, you should modify your kernel command line to match. Consult your operating system documentation to determine the best way to modify a kernel command line argument for your operating system.

For example, on RHEL or CentOS 7 or 8, using grub2, you can use the following steps to enable transparent hugepages:

1. Append "transparent_hugepage=always" to `GRUB_CMDLINE_LINUX` in `/etc/default/grub`.

    ```sh
    GRUB_CMDLINE_LINUX="rd.lvm.lv=rhel/root rd.lvm.lv=rhel/swap ... transparent_hugepage=always"
    ```

1. Rebuild `/boot/grub2/grub.cfg` using grub2-mkconfig.

    Be sure to take a backup of the existing `/boot/grub2/grub.cfg` before rebuilding.

    On BIOS-based machines:

    ```sh
    grub2-mkconfig -o /boot/grub2/grub.cfg
    ```

    On UEFI-based machines:

    ```sh
    grub2-mkconfig -o /boot/efi/EFI/redhat/grub.cfg
    ```

1. Reboot the system.

## Enable TCMalloc per-CPU caches

YB-Master and YB-TServer use [TCMalloc](https://github.com/google/tcmalloc) to allocate memory. TCMalloc performs best with per-CPU caches, which require the Linux restartable sequences (rseq) feature. If glibc registers rseq first, TCMalloc can't use it and silently falls back to slower per-thread caches. glibc does this in version 2.35 and later, and in some earlier versions that have the change backported, such as glibc 2.34 in RHEL 9. This affects, for example, RHEL 9 and derivatives such as AlmaLinux 9, and Ubuntu 22.04 and later.

To let TCMalloc use per-CPU caches, set `GLIBC_TUNABLES=glibc.pthread.rseq=0` in the environment of the yb-master and yb-tserver processes. The PostgreSQL processes that YB-TServer starts inherit the setting. glibc versions without this tunable ignore it.

{{< warning title="Linux kernels 6.19.0 through 7.0.13" >}}
TCMalloc's use of rseq is broken on these kernels (see [google/tcmalloc#292](https://github.com/google/tcmalloc/issues/292)). Don't set `glibc.pthread.rseq=0` on them; upgrade the kernel to 7.0.14 or later first. To check the kernel version, run `uname -r`.
{{< /warning >}}

If you use systemd to start the servers, add the variable to the `[Service]` section of the yb-master and yb-tserver unit files:

```properties
[Service]
Environment=GLIBC_TUNABLES=glibc.pthread.rseq=0
```

If `GLIBC_TUNABLES` is already set for other tunables, append the new tunable to it with a colon, for example `GLIBC_TUNABLES=<existing-tunables>:glibc.pthread.rseq=0`. A second `GLIBC_TUNABLES` setting replaces the first instead of adding to it.

If you start the servers from a shell, put the variable before the command, for example:

```sh
$ GLIBC_TUNABLES=glibc.pthread.rseq=0 ./bin/yb-tserver --flagfile tserver.conf
```

After restarting the servers, verify that per-CPU caches are active:

```sh
$ grep "TCMalloc per cpu caches active" yb-master.INFO yb-tserver.INFO
```

A value of `1` means per-CPU caches are active, and `0` means TCMalloc is using per-thread caches. The INFO logs are in the `yb-data/master/logs` and `yb-data/tserver/logs` directories under the first directory in `--fs_data_dirs`.

## Configure cgroups for multitenancy

If you intend to use [multitenancy](../../../additional-features/multitenancy/), you need to configure a cgroup that:

- has the CPU controller available (cgroups v2 only);
- is writable by the YB-TServer process; and
- is a leaf cgroup not managed by any other process (no other process moves processes in or out of it, or creates cgroups underneath it).

Creating this cgroup and granting write access generally requires root privileges (running the YB-TServer afterwards does not). The exact steps depend on your operating system and how you run the YB-TServer.

For information on multitenancy and setup, refer to [Set up multitenancy](../../../additional-features/multitenancy/set-up/).
