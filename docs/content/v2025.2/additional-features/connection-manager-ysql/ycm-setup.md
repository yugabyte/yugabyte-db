---
title: Set up YSQL Connection Manager
headerTitle: Set up YSQL Connection Manager
linkTitle: Setup
description: Set up YSQL Connection Manager
headcontent: YSQL Connection Manager flags and settings
menu:
  v2025.2:
    identifier: ycm-setup
    parent: connection-manager
    weight: 10
type: docs
rightNav:
  hideH3: true
  hideH4: true
---

## Start YSQL Connection Manager

<ul class="nav nav-tabs nav-tabs-yb">
  <li >
    <a href="#yugabyted" class="nav-link active" id="yugabyted-tab" data-bs-toggle="tab" role="tab" aria-controls="yugabyted" aria-selected="true">
      <img src="/icons/database.svg" alt="Server Icon">
      Local
    </a>
  </li>
  <li>
    <a href="#platform" class="nav-link" id="platform-tab" data-bs-toggle="tab" role="tab" aria-controls="platform" aria-selected="false">
      <img src="/icons/server.svg" alt="Server Icon">
      YugabyteDB Anywhere
    </a>
  </li>
  <li>
    <a href="#aeon" class="nav-link" id="aeon-tab" data-bs-toggle="tab" role="tab" aria-controls="aeon" aria-selected="false">
      <img src="/icons/cloud.svg" alt="Cloud Icon">
      YugabyteDB Aeon
    </a>
  </li>
</ul>

<div class="tab-content">
  <div id="yugabyted" class="tab-pane fade show active" role="tabpanel" aria-labelledby="yugabyted-tab">

To start a YugabyteDB cluster with YSQL Connection Manager, set the [yb-tserver](../../../reference/configuration/yb-tserver/) flag `enable_ysql_conn_mgr` to true.

For example, to create a single-node cluster with YSQL Connection Manager using [yugabyted](../../../reference/configuration/yugabyted/), use the following command:

```sh
./bin/yugabyted start --tserver_flags "enable_ysql_conn_mgr=true" --ui false
```

When `enable_ysql_conn_mgr` is set, each YB-TServer starts the YSQL Connection Manager process along with the PostgreSQL process. You should see one YSQL Connection Manager process per YB-TServer.

{{< note >}}

To create a large number of client connections, ensure that "SHMMNI" (the maximum number of concurrent shared memory segments an OS allows) as well as [ulimit](../../../deploy/manual-deployment/system-config/#set-ulimits) is set correctly as follows:

1. Open the file `/etc/sysctl.conf`.
1. Add `kernel.shmmni = 32768` (support for 30000 clients) at the end of the file.
1. To refresh the settings, use `sudo sysctl -p`.
{{< /note >}}

  </div>
  <div id="platform" class="tab-pane fade" role="tabpanel" aria-labelledby="platform-tab">

{{<tags/feature/ea idea="1368">}}While in Early Access, YSQL Connection Manager is not available in YugabyteDB Anywhere by default. To make connection pooling available, set the **Allow users to enable or disable connection pooling** Global Runtime Configuration option (config key `yb.universe.allow_connection_pooling`) to true. Refer to [Manage runtime configuration settings](../../../yugabyte-platform/administer-yugabyte-platform/manage-runtime-config/). You must be a Super Admin to set global runtime configuration flags.

To enable built-in connection pooling for universes deployed using YugabyteDB Anywhere:

- Turn on the **Connection pooling** option when creating a universe. Refer to [Create a multi-zone universe](../../../yugabyte-platform/create-deployments/create-universe-multi-zone/#advanced-configuration).
- Edit connection pooling on an existing universe. Refer to [Edit connection pooling](../../../yugabyte-platform/manage-deployments/edit-universe/#edit-connection-pooling).

Note that when managing universes using YugabyteDB Anywhere, do not set the following flags manually: `enable_ysql_conn_mgr`, `ysql_conn_mgr_port`, or `pgsql_proxy_bind_address`. To customize other [Connection Manager settings](#configure), use [Edit configuration flags](../../../yugabyte-platform/manage-deployments/edit-config-flags/#connection-pooling-flags) (**Actions > Edit Flags**).

**Connect**

To connect to YSQL Connection Manager, use the [ysqlsh](../../../api/ysqlsh/) command with the [`-h <IP>`](../../../api/ysqlsh/#h-hostname-host-hostname) flag, instead of specifying the Unix-domain socket directory.

Using the socket directory along with [`-p`](../../../api/ysqlsh/#p-port-port-port) (custom PostgreSQL port or default 6433) will connect you to the PostgreSQL process, not the YSQL Connection Manager process.

  </div>
  <div id="aeon" class="tab-pane fade" role="tabpanel" aria-labelledby="aeon-tab">

{{<tags/feature/ea idea="1368">}}You can enable built-in connection pooling on YugabyteDB Aeon clusters in the following ways:

- When [creating a cluster](/stable/yugabyte-cloud/cloud-basics/create-clusters/), turn on the **Connection Pooling** option.
- For clusters that are already created, navigate to the cluster **Settings>Connection Pooling** tab.

Enabling connection pooling on an Aeon cluster gives 10 client connections for every server connection by default.

  </div>
</div>

## Configure

By default, when YSQL Connection Manager is enabled, it uses the port 5433, and the backend database is assigned a random free port.

To explicitly set a port for YSQL, you should specify ports for the flags `ysql_conn_mgr_port` and [ysql_port](../../../reference/configuration/yugabyted/#advanced-flags).

The following table describes YB-TServer flags related to YSQL Connection Manager:

| Flag | Description |
| :--- | :---------- |
| enable_ysql_conn_mgr | Enables YSQL Connection Manager for the cluster. YB-TServer starts a YSQL Connection Manager process as a child process.<br>Default: false |
| enable_ysql_conn_mgr_stats | Enable statistics collection from YSQL Connection Manager. These statistics are displayed at the endpoint `<ip_address_of_cluster>:13000/connections`. <br>Default: true |
| ysql_conn_mgr_idle_time | Specifies the maximum idle time (in seconds) allowed for database connections created by YSQL Connection Manager. If a database connection remains idle without serving a client connection for a duration equal to, or exceeding this value, it is automatically closed by YSQL Connection Manager.<br>Default: 180 |
| ysql_conn_mgr_jitter_time | Jitter duration (in seconds) up to which an idle server connection may be kept open beyond its idle timeout (`ysql_conn_mgr_idle_time`). This avoids sudden bursts of connections closing simultaneously during connection bursts.<br>Default: 120 |
| ysql_conn_mgr_max_client_connections | Maximum number of concurrent client connections allowed.<br>Default: 10000 |
| ysql_conn_mgr_min_conns_per_db | Minimum number of server connections that is present in the pool. This limit is not considered while closing a broken server connection.<br>Default: 1 |
| ysql_conn_mgr_max_pools | Maximum total number of pools supported by YSQL Connection Manager. This includes pools corresponding to dropped users and databases.<br>Default: 10000 |
| ysql_conn_mgr_control_connection_pool_size | Maximum number of concurrent control connections in YSQL Connection Manager. If set to 0, the limit is 0.1 * `ysql_max_connections`.<br>Default: 0 |
| ysql_conn_mgr_num_workers | Number of worker threads used by YSQL Connection Manager. If set to 0, the number of worker threads will be half of the number of CPU cores.<br>Default: 0 |
| ysql_conn_mgr_cache_coroutine | Per-worker limit on finished coroutines' allocated memory that YSQL Connection Manager keeps for reuse. That memory stays cached until the next time it is required, instead of being released back to the kernel immediately. Each client connection runs on a coroutine, and allocating and deallocating the required coroutine memory takes a process-wide lock. Set to 0 to disable reuse, which can serialize workers at a high connection rate. The cache does not shrink, so a non-zero limit reserves that memory for up to `ysql_conn_mgr_num_workers` times the limit coroutines for the life of the process. v2025.2.7.0 and later only.<br>Default: 256 |
| ysql_conn_mgr_stats_interval | Interval (in seconds) for updating YSQL Connection Manager statistics.<br>Default: 1 |
| ysql_conn_mgr_superuser_sticky | Make superuser connections sticky.<br>Default: true |
| ysql_conn_mgr_port | YSQL Connection Manager port to which clients can connect. This must be different from the PostgreSQL port set via `pgsql_proxy_bind_address`.<br>Default: 5433 |
| ysql_conn_mgr_server_lifetime | The maximum duration (in seconds) that a backend PostgreSQL connection managed by YSQL Connection Manager can remain open after creation.<br>Default: 3600 |
| ysql_conn_mgr_log_settings | Comma-separated list of log settings for YSQL Connection Manager, which may include `log_debug`, `log_session`, `log_query`, and `log_stats`. Only the log settings present in this string are enabled; omitted settings remain disabled. `log_config` is accepted for backward compatibility but has no effect, as config logging is always on.<br>Default: "" |
| ysql_conn_mgr_log_max_size | Maximum YSQL Connection Manager log size (in bytes) after which the log file is rolled over. Set to 0 to disable size-based rollover.<br>Default: 0 |
| ysql_conn_mgr_log_rotate_interval | Duration (in seconds) after which the YSQL Connection Manager log file is rolled over. Set to 0 to disable time-based rollover.<br>Default: 0 |
| ysql_conn_mgr_use_auth_backend | When set to false (the default), Connection Manager uses an authentication passthrough mechanism, where backends from a pool of "control backends" are reused for all authentication requests, which reduces new connection acquisition latency. When set to true ("auth backend mode"), each incoming authentication request is handled by a freshly spawned postgres backend. Contact {{% support-general %}} before attempting to change this flag. Starting with v2025.2.9.0, the default is false; in earlier v2025.2 releases the default was true. The default is the same for all deployment types, including YugabyteDB Anywhere and YugabyteDB Aeon, unless an administrator sets it explicitly. Upgrading does not require any additional steps.<br>Default: false |
| ysql_enable_read_request_cache_for_connection_auth | Uses the YB-TServer response cache during connection authentication to prefetch authorization catalog metadata (for example, role and database ACL information), reducing YB-Master RPC overhead and improving connection acquisition latency when YSQL Connection Manager is enabled. Requires [ysql_enable_read_request_caching](../../../reference/configuration/yb-tserver/#ysql-enable-read-request-caching) which is enabled by default. Not supported when login profiles are enabled ([ysql_enable_profile](../../../reference/configuration/yb-tserver/#ysql-enable-profile)). Auth cache entries are refreshed according to `pg_cache_response_trust_auth_lifetime_limit_ms` (default is 60000 ms) and when the catalog version increments. v2025.2.4.0 and later only.<br>Default: false. |
| pg_cache_response_trust_auth_lifetime_limit_ms | Maximum age (in milliseconds) for reusing auth cache entries when ysql_enable_read_request_cache_for_connection_auth is enabled. After this limit, the next authentication request refreshes the cache instead of serving stale data. Auth changes usually take effect sooner via catalog invalidation. v2025.2.4.0 and later only.<br>Default: 60000. |
| ysql_conn_mgr_auth_msg_timeout | Maximum time (in milliseconds) a client has to log in, counted from when YSQL Connection Manager accepts its connection. The client's TLS handshake, startup packet, and authentication messages must all arrive within this time, or the connection is closed. Similar to the PostgreSQL `authentication_timeout` parameter. v2025.2.3.0 and later only.<br>Starting with v2025.2.10.0, the timeout covers the whole login and the default is 60000. In v2025.2.3.0 to v2025.2.9.x, the timeout applies separately to the TLS handshake, the startup packet, and each authentication message, and the default is 15000. If you set this flag explicitly, your value still applies after you upgrade to v2025.2.10.0 or later, but it then limits the whole login; review the value before upgrading.<br>Default: 60000 (v2025.2.10.0 and later); 15000 (earlier releases). |
| ysql_conn_mgr_readahead_buffer_size | Size of the per-connection buffer (in bytes) used for IO read-ahead operations in YSQL Connection Manager.<br>Default: 8192 |
| ysql_conn_mgr_tcp_keepalive | TCP keepalive time (in seconds) in YSQL Connection Manager. Set to zero to disable keepalive.<br>Default: 15 |
| ysql_conn_mgr_tcp_keepalive_keep_interval | TCP keepalive interval (in seconds) in YSQL Connection Manager. Only applicable if 'ysql_conn_mgr_tcp_keepalive' is enabled.<br>Default: 75 |
| ysql_conn_mgr_tcp_keepalive_probes | Number of TCP keepalive probes in YSQL Connection Manager. Only applicable if `ysql_conn_mgr_tcp_keepalive` is enabled.<br>Default: 9 |
| ysql_conn_mgr_tcp_keepalive_usr_timeout | TCP user timeout (in milliseconds) in YSQL Connection Manager. Only applicable if 'ysql_conn_mgr_tcp_keepalive' is enabled. When set to a value greater than 0, transmitted data may remain unacknowledged for at most this duration before the connection is forcibly closed; 0 uses the operating system default.<br>Default: 0 |
| ysql_conn_mgr_pool_timeout | Server pool wait timeout (in milliseconds) in YSQL Connection Manager. This is the time clients wait for an available server, after which they are disconnected. If set to zero, clients wait for server connections indefinitely.<br>Default: 0 |
| ysql_conn_mgr_sequence_support_mode | Sequence support mode when YSQL Connection Manager is enabled. When set to `pooled_without_curval_lastval`, the `currval()` and `lastval()` functions are not supported. When set to `pooled_with_curval_lastval`, `currval()` and `lastval()` return the value from whichever backend runs the query, which may be another client's value; if that backend hasn't called `nextval()` for the sequence, they fail with a "not yet defined" error; see [Limitations](#limitations). For both settings, monotonic sequence order is not guaranteed if `ysql_sequence_cache_method` is set to `connection` (see {{<issue 36294>}}). To also support monotonic order, set this flag to `session`; for exceptions, see [Limitations](#limitations).<br>Default: pooled_without_curval_lastval |
| ysql_conn_mgr_optimized_session_parameters | Optimize usage of session parameters in YSQL Connection Manager. If set to false, all applied session parameters are replayed at transaction boundaries for each client connection.<br>Default: true |
| ysql_conn_mgr_max_prepared_statements | Soft limit on prepared statements per server connection. When exceeded, the least recently used statements are closed on the backend (enforced periodically, so the count can temporarily exceed this value). Set to 0 to disable eviction. In v2025.2.8.0 and later, `Close` of a named protocol-level prepared statement does not drop it, so this eviction is how Connection Manager closes those statements. `Close` of the unnamed prepared statement is forwarded to the backend and drops it. `DEALLOCATE` of a protocol-level prepared statement does not drop it. `DEALLOCATE` still drops a SQL-level prepared statement created with `PREPARE`. v2025.2.3.0 and later only.<br>Default: 500. In v2025.2.6.0 and later, 100. |
| ysql_conn_mgr_reserve_internal_conns | The number of physical connections to reserve for internal operations, out of the total number of connections (per node) as set using [ysql_max_connections](../../../reference/configuration/yb-tserver/#ysql-max-connections). The reserved connections bypass YSQL Connection Manager; the remaining connections are available for the Connection Manager pool. For example, if `ysql_max_connections` is 300 and this flag is set to 15, YSQL Connection Manager will have a physical connection limit of 285 (300 - 15) per node. v2025.2.1.0 and later only.<br>Default: 15. |
| ysql_conn_mgr_alter_guc_adoption_strategy | Strategy used by YSQL Connection Manager to adopt configuration parameter (GUC) settings changed by ALTER ROLE and ALTER DATABASE statements. One of `fluctuating`, `gradual`, or `connection_static`. See [ALTER ROLE SET and ALTER DATABASE SET commands](#alter-role-set-and-alter-database-set-commands).<br>Default: gradual. v2025.2.4.0 and later only. |
| ysql_conn_mgr_alter_guc_stale_backend_ttl_ms | Maximum time (in milliseconds) that a backend which doesn't have the latest ALTER GUC settings is allowed to stay alive. When set to a positive value, stale backends are terminated uniformly within the TTL period after the ALTER is executed. `-1` means no action is taken on stale backends; `0` means stale idle backends are destroyed immediately and stale active backends are destroyed when they next become idle. Applies regardless of the `ysql_conn_mgr_alter_guc_adoption_strategy` setting.<br>Default: 60000. v2025.2.4.0 and later only. |
| ysql_conn_mgr_internal_conn_db | Database to which YSQL Connection Manager connects when creating internal control connections. v2025.2.4.0 and later only.<br>Default: yugabyte. |
| ysql_conn_mgr_internal_conn_user | Username used by YSQL Connection Manager when creating internal control connections (for example, for authentication passthrough and internal queries). Replaces the deprecated `ysql_conn_mgr_username` flag. v2025.2.4.0 and later only.<br>Default: yugabyte. |
| ysql_conn_mgr_socket_listen_backlog | Maximum number of pending TCP connections queued by the kernel on Connection Manager's listening socket (the backlog argument to `listen(2)`). Incoming connections beyond this limit may be refused or dropped during heavy connection bursts. v2025.2.4.0 and later only.<br>Default: 128. |
| ysql_conn_mgr_wait_timeout_ms | Wait time (in milliseconds) before timing out while sending or receiving packets on the Connection Manager socket.<br>Default: 10000 |
| ysql_conn_mgr_backend_drain_timeout_ms | Upper bound (in milliseconds) that Connection Manager synchronously waits for a backend's socket to close when closing the backend connection. 0 skips the wait (may cause "sorry, too many clients already"); too high can reduce throughput. v2025.2.4.0 and later only.<br>Default: 100. |
| ysql_conn_mgr_enable_parse_queue_tracking | Track in-flight Parse operations so prepared-statement state can be reconciled with the backend after errors. Disabling can cause errors such as "prepared statement does not exist". v2025.2.4.0 and later only.<br>Default: true. |
| ysql_conn_mgr_wait_for_rfq_on_sync | When enabled, stop reading further client packets after forwarding a Sync message until the matching ReadyForQuery is received, preventing cross-Sync pipelining. Disabling can cause correctness issues with pipelining. v2025.2.4.0 and later only.<br>Default: true. |
| ysql_conn_mgr_tcmalloc_gc_interval | Interval (in seconds) between TCMalloc page-heap garbage collection (GC) checks in YSQL Connection Manager. Set to 0 to disable periodic GC. v2025.2.4.0 and later only.<br>Default: 300. |
| ysql_conn_mgr_tcmalloc_sample_period | Interval (in bytes) at which TCMalloc samples allocations for Connection Manager. Only in effect when `ysql_conn_mgr_dump_heap_snapshot_interval` is greater than 0.<br>Default: 1048576 |
| ysql_conn_mgr_dump_heap_snapshot_interval | If greater than 0, dumps the TCMalloc current heap snapshot of the Connection Manager process to the logs every N seconds.<br>Default: 0 |

### Deprecated flags

| Deprecated | Use instead |
| :--------- | :---------- |
| ysql_conn_mgr_username | ysql_conn_mgr_internal_conn_user<br>v2025.2.4.0 and later |
| ysql_conn_mgr_password | Not used; internal connections authenticate with the TServer key in v2024.1.0.0 and later |
| ysql_conn_mgr_max_phy_conn_percent | ysql_conn_mgr_reserve_internal_conns<br>v2025.2.1.0 and later |
| ysql_conn_mgr_deallocate_if_invalid_prep_stmt (only available in v2025.2.3.0) | Removed. In v2025.2.4.0 through v2025.2.7.0, `ysql_conn_mgr_enable_prep_stmt_close`. |
| ysql_conn_mgr_enable_prep_stmt_close | Deprecated in v2025.2.8.0; has no effect. `Close` of a named protocol-level prepared statement is a no-op. Connection Manager closes those statements by LRU eviction (`ysql_conn_mgr_max_prepared_statements`). `Close` of the unnamed prepared statement is forwarded to the backend and drops it. Available in v2025.2.4.0 through v2025.2.7.0. |
| ysql_conn_mgr_enable_dealloc_reconciliation | Deprecated in v2025.2.8.0; has no effect. No replacement. |
| ysql_yb_conn_mgr_selective_deallocate | Deprecated in v2025.2.8.0; has no effect. `DEALLOCATE` of a protocol-level prepared statement is a no-op. `DEALLOCATE` still drops a SQL-level prepared statement created with `PREPARE`. Available in v2025.2.4.0 through v2025.2.7.0. |
| ysql_conn_mgr_optimized_extended_query_protocol | Deprecated in v2025.2.10.0; has no effect. No replacement. Connection Manager always shares named protocol-level prepared statements across the client connections of a pool, which was the behavior with the default value (`true`). Through v2025.2.9.0;, setting this flag to `false` prevented that sharing; a cluster that ran with `false` shares prepared statements after upgrading to v2025.2.10.0;. Available through v2025.2.9.0;. |


## Authentication methods

The following table outlines the various authentication methods supported by YugabyteDB and their compatibility with YSQL Connection Manager when a connection matches an HBA ([Host-Based Authentication](../../../secure/authentication/host-based-authentication/)) record.

|      | Auth Method | Description |
| :--- | :-----------| :---------- |
| {{<icon/no>}} | Ident Authentication | Server contacts client's OS to verify username that initiated connection, trusting OS-level identity. |
| {{<icon/no>}} | Peer Authentication | For local/Unix socket connections, server checks that the connecting UNIX user matches the requested database user, relying on OS user identity. |
| {{<icon/yes>}} | Plain/Clear Text Password | Standard password-based authentication, though storing passwords in plain text is not recommended. |
| {{<icon/yes>}} | JWT Authentication (OIDC) | Uses JSON Web Tokens (JWT) from an external Identity Provider (IDP) to securely transmit authentication and authorization information. |
| {{<icon/yes>}} | LDAP Authentication | Verifies users against a centralized directory service using Lightweight Directory Access Protocol (LDAP). |
| {{<icon/no>}} | GSS API or Kerberos| Enables Kerberos-based authentication through a standardized API, allowing secure, enterprise-grade Single Sign-On (SSO) logins without passwords. <br> **Note**: Testing of this feature with YugabyteDB is currently limited. |
| {{<icon/yes>}} | SCRAM-SHA-256  | A secure password-based authentication that protects credentials using hashing, salting, and challenge-response. |
| {{<icon/no>}} | SCRAM-SHA-256-PLUS  | A variant of SCRAM-SHA-256 over TLS channels that performs TLS channel-binding as part of authentication. |
| {{<icon/yes>}} | MD5 | Password-based authentication where the user's password is by default stored in MD5 encryption format in the database. |
| {{<icon/partial>}} | Cert  | Currently, Connection Manager does not support the HBA [auth-method](../../../secure/authentication/host-based-authentication/#auth-method) `cert`, where the server authenticates users via the client certificate (for example, CN/DN mapping). Client-side `sslmode` (such as verify-ca, verify-full), where the client verifies the *server* certificate, is a different layer and is supported (see [SSL modes and encryption in transit](#ssl-modes-and-encryption-in-transit)). |

## SSL modes and encryption in transit

Client connection behavior and server-side policy are handled separately as follows:

- **SSL mode** (client-side connection behavior): controls whether the client uses TLS and how it verifies the server (disable, allow, prefer, require, verify-ca, verify-full). Connection Manager supports all of these client SSL modes.
- **ysql_hba.conf** ([host-based authentication](../../../secure/authentication/host-based-authentication/)): controls client authentication for YSQL connections, including whether connections must use SSL/TLS, whether the client must present a certificate, and whether the server verifies the client's identity using that certificate. Currently, Connection Manager does not support HBA certificate authentication.

### Encryption in transit

YSQL Connection Manager can be enabled on universes with or without encryption in transit enabled. Connection Manager automatically determines which mode is required and updates the configuration file accordingly. You can review the default settings in the [template configuration file](https://github.com/yugabyte/yugabyte-db/blob/2025.2.2/src/yb/yql/ysql_conn_mgr_wrapper/ysql_conn_mgr.template.conf).

To enable encrypted connections (TLS/SSL) between your client application and YugabyteDB via YSQL Connection Manager, enable client-to-server encryption in transit on your universe by configuring the following [yb-tserver](../../../reference/configuration/yb-tserver/) flags:

- Set [use_client_to_server_encryption](../../../reference/configuration/yb-tserver/#use-client-to-server-encryption) to true.
- Set [certs_for_client_dir](../../../reference/configuration/yb-tserver/#certs-for-client-dir) to the path containing the server TLS certificates.

In v2025.2.8.0 and later, when [openssl_require_fips](../../../reference/configuration/yb-tserver/#openssl-require-fips) is enabled on the YB-TServer, YSQL Connection Manager uses the OpenSSL FIPS provider for client-facing TLS connections. Connection Manager refuses to start if the FIPS provider can't be loaded. The flag selects the provider. To encrypt those connections, also enable `use_client_to_server_encryption`. With YSQL authentication enabled, the auto-generated HBA rule uses `scram-sha-256`, and pgcrypto rejects built-in algorithms that are not FIPS-validated. [Change MD5 passwords](../../../secure/authentication/password-authentication/#migrate-existing-md5-passwords-to-scram-sha-256) before you enable the flag.

For more information on encryption in transit in YugabyteDB, refer to [Encryption in transit](../../../secure/tls-encryption/).

#### Disabled

When encryption in transit is not enabled, TLS is not enabled in the Connection Manager configuration file either.

The default HBA configuration allows unencrypted connections as follows:

```text
# This is an autogenerated file, do not edit manually!
# Internal configuration:
# local all postgres yb-tserver-key
host all all all trust
local all yugabyte trust
```

The following table describes how each client SSL mode behaves when connecting via YSQL Connection Manager with the default HBA configuration and encryption in transit disabled.

| Client SSL mode | Description | Same as PostgreSQL? | Connection succeeds? |
| :--- | :--- | :--- | :--- |
| disable | Client attempts a non-SSL connection | Yes. Unencrypted connection is established. | Yes |
| allow | Tries unencrypted connection first, then secure (encrypted) | Yes. Unencrypted connection is established. | Yes (first non-SSL attempt succeeds) |
| prefer (default in PostgreSQL) | Tries secure connection first, then unencrypted | Yes. Unencrypted connection is established. | Partially. First SSL attempt is rejected by Connection Manager, second non-SSL attempt follows Connection Manager authentication. |
| require | Uses secure connection, fails if not available | Yes. If connection fails, PostgreSQL or Connection Manager sends 'N' (not supported) message to the client; client reports: "server does not support SSL, but SSL was required" | No. Client's SSL attempt is rejected by Connection Manager. |
| verify-ca | Behaves like require. Additionally, verifies server cert against CA, or fails if no valid matching CA certificates are found. | Yes. If connection fails, PostgreSQL or Connection Manager sends 'N' (not supported) message to the client; client reports: "server does not support SSL, but SSL was required" | No. Client's SSL attempt is rejected by Connection Manager. |
| verify-full | Behaves like verify-ca. Additionally, verifies that the server cert matches the host. | Yes. If connection fails, PostgreSQL or Connection Manager sends 'N' (not supported) message to the client; client reports: "server does not support SSL, but SSL was required" | No. Client's SSL attempt is rejected by Connection Manager. |

Adding entries to the default configuration does not change behavior for any of these client SSL modes.

#### Enabled

When encryption in transit is enabled for the cluster (by setting the `use_client_to_server_encryption` and `certs_for_client_dir` flags), Connection Manager automatically switches to require mode (that is, it starts with Odyssey `tls "require"` by reading the TLS-related flags and overwriting the Connection Manager configuration file).

The default HBA file in this mode is as follows:

```text
# This is an autogenerated file, do not edit manually!
# Internal configuration:
# local all postgres yb-tserver-key
hostssl all all all trust
local all yugabyte trust
```

The following table describes how each client SSL mode behaves when connecting via YSQL Connection Manager with the default HBA configuration and encryption in transit enabled.

| Client SSL mode | Description | Same as PostgreSQL? | Connection succeeds? |
| :--- | :--- | :--- | :--- |
| disable | Client attempts a non-SSL connection. | Mostly. Error messages differ. If you add `host all all all trust` to the HBA file, connection fails with Connection Manager, but succeeds with PostgreSQL. | No. Non-SSL attempt is rejected by Connection Manager. |
| allow | Tries unencrypted connection first, then secure | Mostly. Encrypted connection is established. But if you add `host all all all trust` to the HBA file, an encrypted connection is created with Connection Manager, and unencrypted with PostgreSQL. | Partially. First non-SSL attempt is rejected by Connection Manager; second SSL attempt follows Connection Manager authentication. |
| prefer (default in PostgreSQL) | Tries secure connection first, then unencrypted. | Yes. Encrypted connection is established. | Yes. First SSL attempt establishes connection with Connection Manager. |
| require | Uses secure connection, fails if not available. | Yes. Encrypted connection is established. | Yes. An SSL attempt establishes connection with Connection Manager. |
| verify-ca | Behaves like require. Additionally, verifies server cert against CA, or fails if no valid matching CA certificates are found. | Yes. Encrypted connection is established and client verifies the TLS certificate. | Yes. An SSL attempt establishes connection with Connection Manager. |
| verify-full | Behaves like verify-ca. Additionally, verifies that the server cert matches the host. | Yes. Encrypted connection is established and client verifies the TLS certificate and hostname. The handshake happens as follows:<ul><li>Client-side validation: The client checks if the server's certificate is signed by a trusted CA.</li><li>Identity match: The client ensures the certificate's hostname matches the actual server address.</li><li>Connection failure on mismatch: If either check fails, the connection is rejected (for example, JDBC and ysqlsh perform this verification).</li></ul> | Yes. An SSL attempt establishes connection with Connection Manager. |

## Sticky connections

YSQL Connection Manager enables a larger number of client connections to efficiently share a smaller pool of backend processes using a many-to-one multiplexing model. However, in certain cases, a backend process may enter a state that prevents connection multiplexing between transactions. When this occurs, the backend process remains dedicated to a single client connection (hence the term "sticky connection") for the entire session rather than just a single transaction. This behavior deviates from the typical use case, where backend processes are reassigned after each transaction.

Currently, once formed, sticky connections remain sticky until the end of the session. At the end of the session, the backend process corresponding to a sticky connection is destroyed along with the connection, and the connection does not return to the pool.

When using YSQL Connection Manager, sticky connections can form in the following circumstances:

- Creating TEMP tables.
- Declaring a CURSOR using the WITH HOLD attribute.
- Using a PREPARE query (not to be confused with protocol-level preparation of statements).
- Running [LISTEN](../../../api/ysql/the-sql-language/statements/cmd_listen_notify/).
- Calling the `hll_set_max_sparse()` function of the `hll` extension.
- Calling the `hll_set_defaults()` function of the `hll` extension (v2025.2.10.0 and later).
- Superuser connections; if you want superuser connections to not be sticky, set the `ysql_conn_mgr_superuser_sticky` flag to false.
- Using a SEQUENCE with `ysql_conn_mgr_sequence_support_mode` set to `session`. (Other values for this flag provide lesser support without stickiness.)
- Replication connections.
- Setting the following configuration parameters during the session or in the connection's startup parameters:
  - `session_authorization`
  - `role`
  - `default_tablespace`
  - `temp_tablespaces`
  - Any string-type variables of extensions
  - `yb_read_after_commit_visibility`
  - `default_table_access_method` and `default_text_search_config` (v2025.2.10.0 and later)

## ALTER ROLE SET and ALTER DATABASE SET commands

`ALTER ROLE ... SET` and `ALTER DATABASE ... SET` statements change the default values of configuration parameters (GUCs) for a role or database. Because YSQL Connection Manager multiplexes many client sessions over a smaller pool of backend processes, a backend that was created before such an ALTER may not have the new settings. The `ysql_conn_mgr_alter_guc_adoption_strategy` flag controls how existing sessions behave after an ALTER.

| Setting | Description |
| :------ | :---------- |
| fluctuating | No special handling is done. Successive transactions in the same session may run on backends with or without the new settings, so the configuration parameter values observed by the session may fluctuate. |
| gradual | Default. Existing sessions gradually adopt the new settings. Subsequent transactions are routed to backends that have the latest ALTER settings. |
| connection_static | Existing sessions retain the configuration parameter settings they had at the time of connection and never observe later ALTER statements. This is closest to the behavior of vanilla PostgreSQL. |

In both the `gradual` and `connection_static` modes, new sessions always observe the effects of ALTER statements that were issued before they were created.

Independent of the adoption strategy, the `ysql_conn_mgr_alter_guc_stale_backend_ttl_ms` flag bounds how long backends that don't have the latest ALTER settings ("stale" backends) are allowed to stay alive, so that they are eventually recycled. Only _idle_ stale backends are terminated: a stale backend that is currently running a transaction is never interrupted, and is recycled only after it becomes idle. As a result, the effective lifetime of a stale backend can exceed the configured TTL if it stays busy.

## Audit logging with pgaudit

[pgaudit](../../../secure/audit-logging/audit-logging-ysql/) works with YSQL Connection Manager. Configure pgaudit parameters with `ALTER ROLE ... SET`, `ALTER DATABASE ... SET`, or the `ysql_pg_conf_csv` flag.

pgaudit behaves differently from PostgreSQL in the following ways:

- **ALTER ROLE SET and ALTER DATABASE SET changes reach existing sessions.** In PostgreSQL, a statement such as `ALTER ROLE app SET pgaudit.log = 'none'` applies only to sessions that connect afterwards. In v2025.2.4.0 and later, with the default `gradual` adoption strategy, an existing session starts using the new value when its next transaction runs on a backend that has it. For example, if you turn off auditing for a role, its existing sessions stop being audited mid-session; if you turn auditing on, they start being audited without reconnecting. To keep existing sessions on the values they connected with, as in PostgreSQL, set `ysql_conn_mgr_alter_guc_adoption_strategy` to `connection_static`. In earlier versions, the flag isn't available, and successive transactions in an existing session can see either the old or the new value, depending on which backend runs them. For details, see [ALTER ROLE SET and ALTER DATABASE SET commands](#alter-role-set-and-alter-database-set-commands).

- **STATEMENT_ID isn't sequential within a session.** pgaudit numbers statements with a counter in the backend process that runs them. Because sessions share backends, a session's STATEMENT_IDs can start above 1, skip numbers, and repeat after the session moves to another backend, and two sessions can log the same ID. As a result, a gap in STATEMENT_IDs doesn't mean that a statement went unlogged.

    STATEMENT_ID still groups the audit lines of a single statement. A statement always runs on one backend, so STATEMENT_ID together with the backend's `%c` (session ID) escape of `log_line_prefix` identifies the statement, and SUBSTATEMENT_ID numbers its substatements as in PostgreSQL.

    Don't use STATEMENT_ID, `%p` (process ID), or `%c` to group audit lines by client session, because they identify the backend, not the client session. Instead, have each client set a distinct `application_name` and add `%a` to `log_line_prefix`, or combine `%u` (user) and `%d` (database) with the statement text and timestamp. The `%h` and `%r` (client host) escapes show the address of YSQL Connection Manager, not of the client. {{<issue 38087>}}

## Limitations

- YSQL Connection Manager can route up to 10,000 connection pools. This includes pools corresponding to dropped users and databases.
- After a role is dropped, the first statement in any of its existing sessions that looks up the role (for example, `SELECT current_user`) fails with `invalid role OID`, and YSQL Connection Manager then disconnects all sessions of that role connected through the same node. It also disconnects them if it needs to open a new backend for the role, for example, when concurrent queries exceed the number of open backends. Until one of these happens, the sessions keep working. Disconnected sessions fail with errors such as `remote server read/write error` or `failed to get remote server connection`. In PostgreSQL, such sessions stay connected and only statements that look up the role fail. To avoid these errors, disconnect clients using a role before dropping it. {{<issue 35643>}}
- Prepared statements may be visible to other sessions in the same connection pool. {{<issue 24652>}}
- A named protocol-level prepared statement can run with a cached generic plan that was built with another client's planner settings, such as `enable_seqscan` or `max_parallel_workers_per_gather`. See [Avoid relying on planner settings in prepared statements](../ycm-best-practices/#avoid-relying-on-planner-settings-in-prepared-statements). {{<issue 30406>}}
- In v2025.2.8.0 and later, `Close` of a named protocol-level prepared statement is a no-op. `Close` of the unnamed prepared statement is forwarded to the backend and drops it. `DEALLOCATE` of a protocol-level prepared statement is a no-op. Connection Manager closes named protocol-level statements only when LRU eviction runs (`ysql_conn_mgr_max_prepared_statements`) as a server connection is released to the pool; on sticky connections they are kept until the client disconnects. `DEALLOCATE` still drops a SQL-level prepared statement created with `PREPARE`. {{<issue 33566>}}
- Currently, you can't apply custom configurations to individual pools. The YSQL Connection Manager configuration applies to all pools.
- When YSQL Connection Manager is enabled, the backend PID stored using JDBC drivers may not be accurate. This does not affect backend-specific functionalities (for example, cancel queries), but this PID should not be used to identify the backend process.
- `idle_session_timeout` doesn't time out non-sticky client connections. The timeout applies to the pooled backend, not to your client connection. {{<issue 36766>}}
  - When a client sets `idle_session_timeout` (with `SET`, `ALTER ROLE ... SET`, or `ALTER DATABASE ... SET`), the setting stays on the backend after the transaction ends. The backend exits after it has been idle in the pool longer than the timeout.
  - A non-sticky client that set the timeout is never closed, however long it stays idle. Connection Manager doesn't yet provide an idle timeout for non-sticky client connections.
  - In v2025.2.8.1 and earlier, Connection Manager can give the exited backend to the next client of the same user and database. That client fails with a `remote server read/write error ... Broken pipe` error (SQLSTATE `08006`) and is disconnected. In v2025.2.9.0 and later, Connection Manager detects that the backend has exited and gives the client another one.
  - A sticky connection, such as a superuser connection with default settings, keeps its backend. It's closed after being idle longer than the timeout, as in PostgreSQL, but with the `Broken pipe` error instead of the PostgreSQL idle-session timeout error.
- `pg_terminate_backend` terminates a backend process, not a client connection. {{<issue 23154>}}
  - A client that is idle between transactions doesn't hold a backend. A script that terminates idle sessions found in `pg_stat_activity` therefore closes pooled backends, which Connection Manager reopens as needed. It doesn't reduce the number of client connections.
  - Terminating a backend that is running a client's transaction, or that serves a sticky connection, disconnects that client. As in PostgreSQL, the client is disconnected, but with a `remote server read/write error ... Broken pipe` error (SQLSTATE `08006`) instead of the PostgreSQL `terminating connection due to administrator command` error.
  - In v2025.2.8.1 and earlier, the next client that is given a backend terminated this way can fail with the same error and is disconnected. In v2025.2.9.0 and later, Connection Manager gives that client another backend.
- By default, `currval` and `lastval` functions do not work when YSQL Connection Manager is enabled. To use them, set `ysql_conn_mgr_sequence_support_mode` to `session`, subject to the `session` limitation described in this list.
- With `ysql_conn_mgr_sequence_support_mode` set to `pooled_with_curval_lastval`, `currval` and `lastval` return values from the backend that runs the query, not from your session. A client can see a value that another client's `nextval` generated on that backend, and DISCARD SEQUENCES clears these values only on the backend that runs it. {{<issue 36294>}}
- With `ysql_conn_mgr_sequence_support_mode` set to `pooled_with_curval_lastval`, after your queries move to a different backend, `currval` and `lastval` fail with a "not yet defined in this session" error, even if you called `nextval` earlier in the session. {{<issue 36294>}}
- If `ysql_conn_mgr_sequence_support_mode` is set to `pooled_with_currval_lastval` (the spelling used in some release notes), YSQL Connection Manager behaves as with `pooled_with_curval_lastval`, except that on a backend that hasn't called `nextval`, `currval` returns the sequence's start value and `lastval` returns 0 instead of failing. {{<issue 36297>}}
- With `ysql_conn_mgr_sequence_support_mode` set to `pooled_without_curval_lastval` or `pooled_with_curval_lastval` and `ysql_sequence_cache_method` set to `connection`, `nextval` can return values from a range that a backend cached before the sequence was reset by `setval`, ALTER SEQUENCE ... RESTART, or TRUNCATE ... RESTART IDENTITY, even in the session that made the change. {{<issue 36296>}}
- Before v2025.2.9.0, with `ysql_conn_mgr_sequence_support_mode` set to `session`, the connection doesn't become sticky when `nextval` is called in a transaction that rolls back, or, with `ysql_sequence_cache_method` set to `connection`, when `nextval` returns a value from a range that the backend cached for an earlier session. A later `currval` or `lastval` in the same session can then run on a different backend and fail with a "not yet defined in this session" error, and the session's `nextval` values can go backwards. {{<issue 36295>}}
- YSQL Connection Manager does not yet support IPv6 connections. {{<issue 24765>}}
- Currently, [auth-method](../../../secure/authentication/host-based-authentication/#auth-method) `cert` is not supported for host-based authentication. {{<issue 20658>}}
- For clients connected through YSQL Connection Manager, `pg_stat_ssl` shows `ssl` as `false` and `version`, `cipher`, `bits`, `client_dn`, `client_serial`, and `issuer_dn` as `NULL`, even when the client connects using TLS. {{<issue 32704>}}
- For clients connected through YSQL Connection Manager, the [sslinfo](https://www.postgresql.org/docs/15/sslinfo.html) extension functions report no TLS and no client certificate, even when the client connects using TLS. `ssl_is_used()` and `ssl_client_cert_present()` return false; `ssl_version()`, `ssl_cipher()`, `ssl_client_serial()`, `ssl_client_dn()`, `ssl_issuer_dn()`, `ssl_client_dn_field()`, and `ssl_issuer_field()` return null; and `ssl_extension_info()` returns no rows. Don't use these functions in row-level security policies, audit triggers, or other access checks when Connection Manager is enabled. {{<issue 32704>}}
- Using auth-backends (`ysql_conn_mgr_use_auth_backend=true`) to authenticate client connections can result in higher connection acquisition latencies. The default is `false` (authentication passthrough). Contact {{% support-general %}} before attempting to change `ysql_conn_mgr_use_auth_backend`. {{<issue 25313>}}
- Unix socket connections to YSQL Connection Manager are not supported. {{<issue 20048>}}
- Connection manager is not supported or included in the MacOS YugabyteDB releases, and there are currently no plans to support it.
- The logical client version increment caused by an ALTER ROLE SET or ALTER DATABASE SET query is only observed by the YSQL Connection Manager instance on the node where the ALTER was executed; it is not yet propagated to Connection Manager instances on other nodes. As a result, the stale-backend TTL (`ysql_conn_mgr_alter_guc_stale_backend_ttl_ms`) takes effect only on that node, and stale backends on other nodes do not respect the TTL. New connections on all nodes continue to observe the settings of the latest ALTER. For more information on how ALTER statements are handled, see [ALTER ROLE SET and ALTER DATABASE SET commands](#alter-role-set-and-alter-database-set-commands). {{<issue 30425>}}
