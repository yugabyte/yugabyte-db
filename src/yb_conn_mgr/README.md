# Connection Manager pooler

This directory holds the connection pooler and what a product that embeds it (the "host") has to
provide. YugabyteDB, which runs it as YSQL Connection Manager, is the one existing host.

- `odyssey/`: the pooler, a fork of Odyssey.
- `protocol/yb_conn_mgr_protocol.h`: the private extension of the Postgres wire protocol, shared by
  the pooler and Postgres. It defines extra packet types and the `yb_ycm_internal_*` startup
  parameters.
- `protocol/ysql_conn_mgr_stats.h`: names of some environment variables, and the layout of the
  shared memory segment through which the pooler publishes connection statistics.
- `core-api/`: the changes to PostgreSQL core that the pooler needs, as patches against stock
  PostgreSQL.

The CMake files under `odyssey/` build the pooler as part of YugabyteDB, or on its own against an
installed PostgreSQL with `odyssey/scripts/build-standalone.sh`.

## What the host must provide

1. **A server password.** The host implements `yb_host_server_password()` (see below). If it returns
   NULL, the pooler logs `the host platform returned no server password, refusing to start` and
   exits with a failure status. A password is the only credential the interface can supply today.
2. **A server that accepts that password** for every role the pooler logs in as: the control
   connection role, and each client's own role, since pooled connections are opened as the client's
   user. The pooler can answer cleartext, MD5 and SCRAM-SHA-256 password requests. The password
   replaces any `storage_password` in the config file.
3. **A server that speaks the protocol extension** in `protocol/yb_conn_mgr_protocol.h`. The pooler
   sends the `yb_ycm_internal_*` startup parameters on every server login.
4. **A control connection role and database**, named by `YB_YSQL_CONN_MGR_USER` and
   `YB_YSQL_CONN_MGR_DB`. Both default to `yugabyte`, so set them if the server has no such role or
   database. The pooler does not check them at startup.
5. **A config file**, whose path is the pooler's only positional argument. YugabyteDB generates its
   own from `src/yb/yql/ysql_conn_mgr_wrapper/ysql_conn_mgr.template.conf`.

YugabyteDB meets 1 and 2 with the tserver key. The tserver passes the key to the pooler in
`YB_YSQL_CONN_MGR_PASSWORD`, and its `yb_host_server_password()` returns that variable. Postgres
checks the key with the `yb-tserver-key` HBA method, which the pooler requests with a startup
parameter. Postgres honors the request only over a Unix socket, and only if
`YB_ALLOW_CLIENT_SET_TSERVER_KEY_AUTH=1` is set in its environment.

## Host platform interface

`odyssey/sources/yb_host_platform.h` declares what the pooler asks of its host:

| Function | Default |
|---|---|
| `yb_host_server_password()` | Returns NULL, so the pooler does not start. |
| `yb_host_heap_profile()` | Returns NULL: no profile is logged. |
| `yb_host_set_heap_sample_period()` | Does nothing. |
| `yb_host_release_free_memory()` | Returns false: nothing was released. |

A host replaces the defaults (`odyssey/sources/yb_host_platform.c`) as a whole, by setting two CMake
variables before it adds `odyssey/`:

- `YB_OD_PLATFORM_SOURCES`: source files, C or C++, that implement all four functions.
- `YB_OD_PLATFORM_LIBRARIES`: libraries those sources need.

YugabyteDB sets them in `yb_setup_odyssey()` (`cmake_modules/YugabyteFunctions.cmake`). Its
implementation is `src/yb/yql/ysql_conn_mgr_wrapper/ysql_conn_mgr_host_platform.cc`.

## Optional environment variables

- `YSQL_CONN_MGR_STATS_KEY`: key of an existing System V shared memory segment with room for
  `yb_max_pools` (config file, default 10000) `ConnectionStats` entries. The pooler exits if it
  cannot attach, and deletes the segment at shutdown. Unset: no statistics.
- `YB_YSQL_CONN_MGR_MAX_QUERY_SIZE`: size limit, in bytes, of the session state packets, auth
  queries and error messages that the pooler builds. Unset: 4096.
- `YB_YSQL_CONN_MGR_WAIT_TIMEOUT_MS`: how long to wait for the server while resetting a connection.
  Unset: 10000.
- `YB_YSQL_CONN_MGR_FULL_TLS_HANDSHAKE`: `false` turns off the Postgres TLS setup for client
  connections. Unset: on.
- `YB_YSQL_CONN_MGR_REQUIRE_FIPS`: `true` makes the pooler exit unless the OpenSSL FIPS provider is
  active. Unset: no check.
- `YB_YSQL_CONN_MGR_DOWARMUP` and `YB_YSQL_CONN_MGR_WARMUP_DB`: `true` and a database name make the
  pooler open server connections at startup. Warmup also needs `YB_YSQL_CONN_MGR_USER` and
  `YB_YSQL_CONN_MGR_PASSWORD`, which it reads without a default. Unset: no warmup.
- `YB_YSQL_CONN_MGR_DUMP_HEAP_SNAPSHOT_INTERVAL` and `YB_YSQL_CONN_MGR_TCMALLOC_SAMPLE_PERIOD`:
  seconds between heap profiles in the log, and the sample period in bytes. Unset: no profiles.
- `YB_YSQLCONNMGR_PDEATHSIG`: signal number the pooler gets when its parent dies. Unset: none.
- For tests only: `YB_YSQL_CONN_MGR_TEST_SHUTDOWN_DELAY_MS` and
  `YB_YSQL_CONN_MGR_DOWARMUP_ALL_POOLS_MODE`.
