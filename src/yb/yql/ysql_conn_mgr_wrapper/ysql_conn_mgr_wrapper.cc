// Copyright (c) YugabyteDB, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
// in compliance with the License.  You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software distributed under the License
// is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
// or implied.  See the License for the specific language governing permissions and limitations
// under the License.

#include "yb/yql/ysql_conn_mgr_wrapper/ysql_conn_mgr_wrapper.h"

#include <algorithm>
#include <cctype>

#include <boost/algorithm/string.hpp>

#include "yb/rpc/secure_stream.h"

#include "yb/util/env_util.h"
#include "yb/util/flag_validators.h"
#include "yb/util/flags/flags_callback.h"
#include "yb/util/format.h"
#include "yb/util/net/net_util.h"
#include "yb/util/string_trim.h"
#include "yb/util/path_util.h"
#include "yb/util/pg_util.h"

#include "yb/yql/pgwrapper/pg_wrapper.h"
#include "yb/yql/ysql_conn_mgr_wrapper/ysql_conn_mgr_stats.h"

DECLARE_bool(openssl_require_fips);
DECLARE_bool(enable_ysql_conn_mgr_stats);
DECLARE_int32(ysql_max_connections);
DECLARE_string(ysql_conn_mgr_warmup_db);
DECLARE_string(TEST_ysql_conn_mgr_dowarmup_all_pools_mode);
DECLARE_bool(ysql_conn_mgr_superuser_sticky);
DECLARE_bool(ysql_conn_mgr_use_auth_backend);
DECLARE_bool(ysql_conn_mgr_version_matching);
DECLARE_bool(ysql_conn_mgr_version_matching_connect_higher_version);
DECLARE_int32(ysql_conn_mgr_max_query_size);
DECLARE_int32(ysql_conn_mgr_wait_timeout_ms);
DECLARE_int32(ysql_conn_mgr_max_pools);
DECLARE_uint32(TEST_ysql_conn_mgr_auth_delay_ms);

// TODO(janand) : GH #17837  Find the optimum value for `ysql_conn_mgr_idle_time`.
DEFINE_NON_RUNTIME_uint32(ysql_conn_mgr_idle_time, 180,
    "Specifies the maximum idle (secs) time allowed for database connections created by "
    "the Ysql Connection Manager. If a database connection remains idle without serving a "
    "client connection for a duration equal to or exceeding the value provided, "
    "it will be automatically closed by the Ysql Connection Manager.");

DEFINE_NON_RUNTIME_uint32(ysql_conn_mgr_num_workers, 0,
  "Number of worker threads used by Ysql Connection Manager. If set as 0 (default value), "
  "the number of worker threads will be half of the number of CPU cores.");

DEFINE_NON_RUNTIME_uint32(ysql_conn_mgr_max_conns_per_db, 0,
    "Maximum number of concurrent database connections Ysql Connection Manager can create per "
    "pool.");

DEFINE_NON_RUNTIME_string(ysql_conn_mgr_internal_conn_user, "yugabyte",
    "Username to be used by Ysql Connection Manager while creating database connections.");

DEPRECATE_FLAG(string, ysql_conn_mgr_username, "04_2026");
DEPRECATE_FLAG(string, ysql_conn_mgr_password, "04_2026");

DEFINE_NON_RUNTIME_string(ysql_conn_mgr_internal_conn_db, "yugabyte",
    "Database to which Ysql Connection Manager will make connections to "
    "inorder to execute internal queries.");

DEFINE_NON_RUNTIME_bool(ysql_conn_mgr_dowarmup, false,
  "Enable precreation of server connections in Ysql Connection Manager. If set false, "
  "the server connections are created lazily (on-demand) in Ysql Connection Manager.");

DEFINE_NON_RUNTIME_uint32(ysql_conn_mgr_min_conns_per_db, 1,
    "Minimum number of physical connections, that will be present in pool. "
    "This limit is not considered while closing a broken physical connection.");

DEPRECATE_FLAG(bool, ysql_conn_mgr_use_unix_conn, "11_2026");

DEFINE_NON_RUNTIME_uint32(ysql_conn_mgr_server_lifetime, 3600,
    "Specifies the maximum duration (in seconds) that a backend PostgreSQL connection "
    "managed by Ysql Connection Manager can remain open after its creation. Once this time "
    "is reached, the connection is automatically closed, regardless of activity, ensuring that "
    "fresh backend connections are regularly maintained.");

DEFINE_RUNTIME_CONN_MGR_FLAG(uint32, max_prepared_statements, 100,
    "Soft limit on prepared statements per server connection. When the limit is exceeded, the"
    "least recently used statements are closed on the backend. This is enforced periodically at "
    "connection detach points, so the actual count may temporarily exceed this value. Set to 0 "
    "to disable LRU eviction.");

DEFINE_RUNTIME_CONN_MGR_FLAG(string, log_settings, "",
    "Comma-separated list of log settings for Ysql Connection Manger, which may include "
    "'log_debug', 'log_session', 'log_query', and 'log_stats'. Only the log settings present "
    "in this string will be enabled. Omitted settings will remain disabled. 'log_config' is "
    "accepted for backward compatibility but has no effect, as config logging is always on.");

DEFINE_RUNTIME_CONN_MGR_FLAG(uint32, log_verbosity, 0,
    "Verbosity of Ysql Connection Manager's VLOG-style debug logging: messages logged at a "
    "level up to this value are written to its log. It is independent of 'log_debug' in "
    "ysql_conn_mgr_log_settings. ysql_conn_mgr_log_vmodule overrides it per source file.");

DEFINE_RUNTIME_CONN_MGR_FLAG(string, log_vmodule, "",
    "Per-source-file overrides of ysql_conn_mgr_log_verbosity, as a comma-separated list of "
    "<pattern>=<verbosity>. A pattern is matched against the name of a Ysql Connection Manager "
    "source file without its extension, and may use the wildcards '*' and '?'. The first "
    "matching entry wins. Example: 'frontend=3,yb_*=1'.");

DEFINE_NON_RUNTIME_uint32(ysql_conn_mgr_auth_msg_timeout, 15000,
    "Maximum time (in milliseconds) to wait for each startup & auth message from client. "
    "If the client does not send a startup or auth packet/response within this timeout, the "
    "connection is closed. Note that this is a per-message timeout, not a total timeout for the "
    "entire auth process. This timeout applies individually to the TLS handshake, startup packet, "
    "and each auth packet received from the client.");

DEFINE_NON_RUNTIME_uint64(ysql_conn_mgr_log_max_size, 0,
    "Max ysql connection manager log size(in bytes) after which the log file gets rolled over");

DEFINE_NON_RUNTIME_uint64(ysql_conn_mgr_log_rotate_interval, 0,
    "Duration(in secs) after which ysql connection manager log will get rolled over");

DEFINE_NON_RUNTIME_uint32(ysql_conn_mgr_readahead_buffer_size, 8192,
    "Set size of per-connection buffer used for io readahead operations in "
    "Ysql Connection Manager");

DEFINE_NON_RUNTIME_CONN_MGR_FLAG(uint32, cache_coroutine, 256,
    "Per-worker limit on the number of finished coroutines Ysql Connection Manager keeps for "
    "reuse. Each client connection runs on a coroutine whose stack is mmap'ed, mprotect'ed and "
    "munmap'ed, and all three take the process-wide address space lock, so at a high connection "
    "rate a limit of 0 (no reuse) serializes the workers against each other. The cache does not "
    "shrink, so a non-zero limit reserves up to ysql_conn_mgr_num_workers * limit stacks for the "
    "life of the process.");

DEFINE_NON_RUNTIME_uint32(ysql_conn_mgr_tcp_keepalive, 15,
    "TCP keepalive time in Ysql Connection Manager. Set to zero, to disable keepalive");

DEFINE_NON_RUNTIME_uint32(ysql_conn_mgr_tcp_keepalive_keep_interval, 20,
    "TCP keepalive interval in Ysql Connection Manager. This is applicable if "
    "'ysql_conn_mgr_tcp_keepalive' is enabled.");

DEFINE_NON_RUNTIME_uint32(ysql_conn_mgr_tcp_keepalive_probes, 4,
    "TCP keepalive probes in Ysql Connection Manager. This is applicable if "
    "'ysql_conn_mgr_tcp_keepalive' is enabled.");

DEFINE_NON_RUNTIME_uint32(ysql_conn_mgr_tcp_keepalive_usr_timeout, 0,
    "TCP user timeout in Ysql Connection Manager. This is applicable if "
    "'ysql_conn_mgr_tcp_keepalive' is enabled.");

DEFINE_NON_RUNTIME_uint32(ysql_conn_mgr_control_connection_pool_size, 0,
    "Maximum number of concurrent control connections in Ysql Connection Manager. "
    "If the value is zero, the default value is 0.1 * ysql_max_connections");

DEFINE_NON_RUNTIME_uint32(ysql_conn_mgr_pool_timeout, 0,
    "Server pool wait timeout(in ms) in Ysql Connection Manager. Time to wait in "
    "milliseconds for an available server. Disconnect client on timeout reach. "
    "If the value is set to zero, the client waits for the server connection indefinitely");

DEPRECATE_FLAG(bool, ysql_conn_mgr_optimized_extended_query_protocol, "10_2026");

DEPRECATE_FLAG(bool, ysql_conn_mgr_enable_prep_stmt_close, "07_2026");
DEPRECATE_FLAG(bool, ysql_conn_mgr_enable_parse_queue_tracking, "09_2026");

DEPRECATE_FLAG(bool, ysql_conn_mgr_enable_dealloc_reconciliation, "07_2026");

DEPRECATE_FLAG(bool, ysql_conn_mgr_deallocate_if_invalid_prep_stmt, "04_2026");

DEFINE_NON_RUNTIME_bool(ysql_conn_mgr_enable_multi_route_pool, true,
    "Enable the use of the dynamic multi-route pooling. "
    "When false, the older static pool sizes are used."
    );

DEFINE_NON_RUNTIME_bool(ysql_conn_mgr_optimized_session_parameters, true,
    "Optimize usage of session parameters in Ysql Connection Manager. "
    "If set to false, session parameters are replayed at transaction boundaries for each "
    "logical connection.");

DEFINE_NON_RUNTIME_uint32(ysql_conn_mgr_jitter_time, 120,
    "Specifies the jitter duration in seconds upto which an idle physical connection may be kept "
    "open beyond its idle timeout duration. This is to avoid sudden bursts of connections closing "
    "when dealing with connection burst sceanrios.");

DEPRECATE_FLAG(uint32, ysql_conn_mgr_max_phy_conn_percent, "12_2025");

DEFINE_NON_RUNTIME_uint32(ysql_conn_mgr_reserve_internal_conns, 15,
  "This flag specifies the number of physical connections to reserve from ysql_max_connections"
  "for internal operations that bypass the YSQL Connection Manager. The remaining connections"
  "are then available for the connection manager's pool. For example, if ysql_max_connections"
  "is 300 and this flag is set to its default of 15, the YSQL Connection Manager will have a"
  "physical connection limit of 285 (300 - 15).");

DEFINE_RUNTIME_uint32(ysql_conn_mgr_pg_conf_wait_timeout_ms, 15000,
    "Timeout in milliseconds for the YSQL Connection Manager to wait for the PostgreSQL process "
    "to be started (and hence for ysql_pg.conf to be freshly written) before reading "
    "ysql_pg.conf to build its own config. If the timeout expires the connection manager start "
    "fails and is retried by its supervisor.");

DEFINE_NON_RUNTIME_uint32(ysql_conn_mgr_dump_heap_snapshot_interval, 0,
    "Dump tcmalloc current heap snapshot of Ysql Connection Manager process. "
    "If set to greater than 0, tcmalloc current heap snapshot will be dumped to the conn mgr "
    "logs after every ysql_conn_mgr_dump_heap_snapshot_interval number of seconds.");

DEFINE_NON_RUNTIME_CONN_MGR_FLAG(bool, wait_for_rfq_on_sync, true,
    "When enabled, the YSQL Connection Manager stops reading further client packets after "
    "forwarding a Sync message and resumes only once the matching ReadyForQuery from the "
    "backend is received, preventing cross-Sync-boundary pipelining. if set to false, there"
    " can be correctness issues with pipelining.");

DEFINE_NON_RUNTIME_uint32(ysql_conn_mgr_tcmalloc_sample_period, 1024 * 1024,
    "Sets the interval at which TCMalloc should sample allocations for connection manager. "
    "Sampling is disabled if this is set to 0. This flag will only be in effect if "
    "ysql_conn_mgr_dump_heap_snapshot_interval is set to greater than 0 i.e if dumping heap "
    "snapshots is enabled. Otherwise we keep the sample period same as what google tcmalloc "
    "has set for connection manager process");

DEFINE_RUNTIME_CONN_MGR_FLAG(uint32, tcmalloc_gc_interval, 300,
    "Interval in seconds between tcmalloc page-heap GC checks in Ysql Connection Manager. "
    "Each tick invokes yb::MemTracker::GcTcmallocIfNeeded(); if the pageheap free-list "
    "overhead exceeds tcmalloc_max_free_bytes_percentage of currently-allocated bytes, the "
    "excess is returned to the OS. Set to 0 to disable periodic GC.");

DEFINE_RUNTIME_CONN_MGR_FLAG(uint32, backend_drain_timeout_ms, 100,
    "Upper bound in milliseconds for which Connection Manager will synchronously wait for a "
    "backend's socket to be closed when closing the backend connection. Setting this to 0 "
    "skips the wait entirely, which may cause subsequent connection attempts to fail with "
    "'sorry, too many clients already'. Setting it too high can cause Connection Manager "
    "worker threads to block on closing sockets, reducing throughput.");

DEFINE_NON_RUNTIME_CONN_MGR_FLAG(uint32, socket_listen_backlog, 128,
    "Maximum number of pending TCP connections queued by the kernel on "
    "Connection Manager's listening socket (the backlog argument to listen(2)). "
    "Incoming connections beyond this limit may be refused or dropped during connection bursts.");

DEFINE_NON_RUNTIME_CONN_MGR_FLAG(bool, pool_attach_check, true,
    "When enabled, before attaching a pooled backend connection to a client, Ysql Connection "
    "Manager checks whether the backend has closed its socket (for example after "
    "pg_terminate_backend() or a backend crash). Such a connection is discarded and another "
    "backend is used, instead of failing the client's query with a broken connection error.");

DEFINE_NON_RUNTIME_CONN_MGR_FLAG(bool, full_tls_handshake, true,
    "When true, Ysql Connection Manager builds its server SSL_CTX via PostgreSQL's "
    "be_tls_init() so the client-facing TLS handshake honours the full set of "
    "PostgreSQL SSL GUCs (ssl_ciphers, ssl_min_protocol_version, ssl_ecdh_curve, "
    "ssl_crl_file, ssl_dh_params_file, etc.). When false, the connection manager "
    "falls back to the original machinarium-managed SSL_CTX that only honours the "
    "cert/key/CA files derived from certs_for_client_dir.");

DEFINE_NON_RUNTIME_CONN_MGR_FLAG(bool, cert_auth, true,
    "When true, Ysql Connection Manager forwards the leaf certificate presented by the client "
    "to the backend in the startup packet, so that hba rules that depend on it (cert, "
    "clientcert=verify-ca, clientcert=verify-full) are evaluated against the real client's "
    "identity instead of the connection manager's. When false, no certificate is forwarded and "
    "such rules see a client that presented none. Requires ysql_conn_mgr_full_tls_handshake, "
    "which is what makes the connection manager verify the client certificate the same way "
    "PostgreSQL would.");

DEFINE_test_flag(uint32, ysql_conn_mgr_shutdown_delay_ms, 0,
    "Time (in ms) that Ysql Connection Manager waits during SIGINT/SIGTERM shutdown before the "
    "process exits.");

namespace {

bool ValidateLogSettings(const char* flag_name, const std::string& value) {
  // 'log_config' is accepted but ignored: config logging is unconditionally enabled.
  const std::unordered_set<std::string> valid_settings = {
      "log_debug", "log_session", "log_query", "log_stats"};

  std::stringstream ss(value);
  std::string setting;
  std::unordered_set<std::string> seen_settings;

  while (std::getline(ss, setting, ',')) {
    setting = yb::util::TrimStr(setting);

    if (setting.empty()) {
      continue;
    }

    if (setting == "log_config") {
      LOG(WARNING) << "'log_config' in " << flag_name << " has no effect: config logging is "
                   << "unconditionally enabled.";
      continue;
    }

    if (valid_settings.find(setting) == valid_settings.end()) {
      LOG_FLAG_VALIDATION_ERROR(flag_name, value)
          << "Invalid log setting '" << setting << "'. Valid options are: "
          << "'log_debug', 'log_session', 'log_query', and 'log_stats'.";
      return false;
    }
  }
  return true;
}

// Must accept exactly what yb_od_vlog_validate_vmodule() in Odyssey accepts: a value this lets
// through and Odyssey rejects would fail its config reload.
bool ValidateLogVmodule(const char* flag_name, const std::string& value) {
  constexpr size_t kMaxVerbosityDigits = 9;
  const auto is_pattern_char = [](unsigned char c) {
    return std::isalnum(c) || c == '_' || c == '.' || c == '-' || c == '*' || c == '?';
  };

  std::stringstream ss(value);
  std::string entry;
  while (std::getline(ss, entry, ',')) {
    if (entry.empty()) {
      continue;
    }

    const auto eq = entry.find('=');
    const bool valid =
        eq != std::string::npos && eq > 0 &&
        std::all_of(entry.begin(), entry.begin() + eq, is_pattern_char) &&
        entry.size() - eq - 1 >= 1 && entry.size() - eq - 1 <= kMaxVerbosityDigits &&
        std::all_of(entry.begin() + eq + 1, entry.end(),
                    [](unsigned char c) { return std::isdigit(c); });
    if (!valid) {
      LOG_FLAG_VALIDATION_ERROR(flag_name, value)
          << "Invalid entry '" << entry << "'. Expected a comma-separated list of "
          << "<pattern>=<verbosity>, where a pattern may contain letters, digits, '_', '.', "
          << "'-', '*' and '?', and a verbosity is a non-negative integer of at most "
          << kMaxVerbosityDigits << " digits.";
      return false;
    }
  }
  return true;
}

} // namespace

DEFINE_validator(ysql_conn_mgr_log_settings, &ValidateLogSettings);
DEFINE_validator(ysql_conn_mgr_log_vmodule, &ValidateLogVmodule);

DEFINE_validator(ysql_conn_mgr_cert_auth,
    FLAG_REQUIRES_FLAG_VALIDATOR(ysql_conn_mgr_full_tls_handshake));

namespace yb {
namespace ysql_conn_mgr_wrapper {

YsqlConnMgrWrapper::YsqlConnMgrWrapper(
    const YsqlConnMgrConf& conf, key_t stat_shm_key, PgProcessStartWaiter pg_start_waiter)
    : conf_(std::move(conf)),
      stat_shm_key_(std::move(stat_shm_key)),
      pg_start_waiter_(std::move(pg_start_waiter)) {}

std::string YsqlConnMgrWrapper::GetYsqlConnMgrExecutablePath() {
  return JoinPathSegments(yb::env_util::GetRootDir("bin"), "bin", "odyssey");
}

Status YsqlConnMgrWrapper::PreflightCheck() {
  return CheckExecutableValid(GetYsqlConnMgrExecutablePath());
}

Status YsqlConnMgrWrapper::Start() {
  auto ysql_conn_mgr_executable = GetYsqlConnMgrExecutablePath();
  RETURN_NOT_OK(CheckExecutableValid(ysql_conn_mgr_executable));

  if (pg_start_waiter_) {
    RETURN_NOT_OK_PREPEND(
        pg_start_waiter_(MonoDelta::FromMilliseconds(FLAGS_ysql_conn_mgr_pg_conf_wait_timeout_ms)),
        "Failed waiting for the PostgreSQL process to be started before reading ysql_pg.conf");
  }

  if (FLAGS_TEST_ysql_conn_mgr_dowarmup_all_pools_mode != "none") {
    LOG(INFO) << "Warmup of server connections is enabled in ysql connection manager";
    if (FLAGS_TEST_ysql_conn_mgr_dowarmup_all_pools_mode == "random") {
      LOG(INFO) << "Random allotment of server connections is enabled in ysql connection manager";
    } else if (FLAGS_TEST_ysql_conn_mgr_dowarmup_all_pools_mode == "round_robin") {
      LOG(INFO) << "Round robin allotment of server connections is enabled in ysql connection "
                << "manager";
    }
    if (FLAGS_ysql_conn_mgr_min_conns_per_db < 3)
      FLAGS_ysql_conn_mgr_min_conns_per_db = 3;
  } else {
    LOG(INFO) << "Warmup of server connections is disabled in ysql connection manager";
  }

  if (FLAGS_ysql_conn_mgr_superuser_sticky)
    LOG(INFO) << "Superuser connections will be made sticky in ysql connection manager";

  std::vector<std::string> argv{
      ysql_conn_mgr_executable, VERIFY_RESULT(conf_.CreateYsqlConnMgrConfigAndGetPath())};
  proc_.emplace(ysql_conn_mgr_executable, argv);
  proc_->SetEnv("YB_YSQLCONNMGR_PDEATHSIG", Format("$0", SIGINT));

  if (getenv("YB_YSQL_CONN_MGR_USER") == NULL) {
    proc_->SetEnv("YB_YSQL_CONN_MGR_USER", FLAGS_ysql_conn_mgr_internal_conn_user);
  }

  if (getenv("YB_YSQL_CONN_MGR_DB") == NULL) {
    proc_->SetEnv("YB_YSQL_CONN_MGR_DB", FLAGS_ysql_conn_mgr_internal_conn_db);
  }

  proc_->SetEnv("YB_YSQL_CONN_MGR_PASSWORD", UInt64ToString(conf_.yb_tserver_key()));

  proc_->SetEnv("YB_YSQL_CONN_MGR_DOWARMUP", FLAGS_ysql_conn_mgr_dowarmup ? "true" : "false");

  proc_->SetEnv("YB_YSQL_CONN_MGR_DOWARMUP_ALL_POOLS_MODE",
                FLAGS_TEST_ysql_conn_mgr_dowarmup_all_pools_mode);

  proc_->SetEnv(
      "YB_YSQL_CONN_MGR_MAX_QUERY_SIZE", std::to_string(FLAGS_ysql_conn_mgr_max_query_size));

  proc_->SetEnv(
      "YB_YSQL_CONN_MGR_WAIT_TIMEOUT_MS", std::to_string(FLAGS_ysql_conn_mgr_wait_timeout_ms));

  proc_->SetEnv(
      "YB_YSQL_CONN_MGR_MAX_POOLS", std::to_string(FLAGS_ysql_conn_mgr_max_pools));

  unsetenv(YSQL_CONN_MGR_SHMEM_KEY_ENV_NAME);
  if (FLAGS_enable_ysql_conn_mgr_stats) {
    if (stat_shm_key_ <= 0) return STATUS(InternalError, "Invalid stats shared memory key.");

    LOG(INFO) << Format(
        "Using shared memory segment with key $0 for collecting Ysql Connection Manager stats",
        stat_shm_key_);

    proc_->SetEnv(YSQL_CONN_MGR_SHMEM_KEY_ENV_NAME, std::to_string(stat_shm_key_));
  }

  unsetenv("YB_YSQL_CONN_MGR_DUMP_HEAP_SNAPSHOT_INTERVAL");
  if (FLAGS_ysql_conn_mgr_dump_heap_snapshot_interval > 0) {
    proc_->SetEnv("YB_YSQL_CONN_MGR_DUMP_HEAP_SNAPSHOT_INTERVAL",
      std::to_string(FLAGS_ysql_conn_mgr_dump_heap_snapshot_interval));
    LOG(INFO) << "TCMalloc heap snapshot is dumped to the conn mgr logs after every "
              << FLAGS_ysql_conn_mgr_dump_heap_snapshot_interval << " seconds";
  }
  unsetenv("YB_YSQL_CONN_MGR_TCMALLOC_SAMPLE_PERIOD");
  if (FLAGS_ysql_conn_mgr_dump_heap_snapshot_interval > 0 &&
      FLAGS_ysql_conn_mgr_tcmalloc_sample_period > 0) {
    proc_->SetEnv("YB_YSQL_CONN_MGR_TCMALLOC_SAMPLE_PERIOD",
      std::to_string(FLAGS_ysql_conn_mgr_tcmalloc_sample_period));
    LOG(INFO) << "TCMalloc sample period is set to: "
              << FLAGS_ysql_conn_mgr_tcmalloc_sample_period << " bytes";
  }

  proc_->SetEnv(YSQL_CONN_MGR_WARMUP_DB, FLAGS_ysql_conn_mgr_warmup_db);

  proc_->SetEnv(
      "YB_YSQL_CONN_MGR_FULL_TLS_HANDSHAKE",
      FLAGS_ysql_conn_mgr_full_tls_handshake ? "true" : "false");

  rpc::SetOpenSSLEnv(&*proc_);

  // Conn mgr cannot tell from OPENSSL_CONF alone that FIPS was required, since that variable can
  // also be inherited from this process's environment, so pass the intent separately. It refuses
  // to start if the provider did not come up.
  proc_->SetEnv(YSQL_CONN_MGR_REQUIRE_FIPS, FLAGS_openssl_require_fips ? "true" : "false");

  unsetenv("YB_YSQL_CONN_MGR_TEST_SHUTDOWN_DELAY_MS");
  if (FLAGS_TEST_ysql_conn_mgr_shutdown_delay_ms > 0) {
    proc_->SetEnv("YB_YSQL_CONN_MGR_TEST_SHUTDOWN_DELAY_MS",
                  std::to_string(FLAGS_TEST_ysql_conn_mgr_shutdown_delay_ms));
  }

#ifdef THREAD_SANITIZER
  // Disable thread leak detection for the Ysql Connection Manager (Odyssey) process.
  // Worker threads may not be joined before exit(0) on SIGINT/SIGTERM shutdown.
  // This mirrors the same approach used for the PostgreSQL process in pg_wrapper.cc.
  {
    static const std::string kTSANOptionsEnvName = "TSAN_OPTIONS";
    const char* tsan_options = getenv(kTSANOptionsEnvName.c_str());
    proc_->SetEnv(
        kTSANOptionsEnvName, std::string(tsan_options ? tsan_options : "") +
                                 " report_thread_leaks=0");
  }
#endif

  RETURN_NOT_OK(proc_->Start());

  LOG(INFO) << "Ysql Connection Manager process running as pid " << proc_->pid();


  return Status::OK();
}

Status YsqlConnMgrWrapper::ReloadConfig() {
  if (!proc_) {
    return STATUS(IllegalState, "Process has not been started");
  }
  return proc_->KillNoCheckIfRunning(SIGHUP);
}

Status YsqlConnMgrWrapper::UpdateAndReloadConfig() {
  RETURN_NOT_OK(conf_.CreateYsqlConnMgrConfigAndGetPath());
  return ReloadConfig();
}

YsqlConnMgrSupervisor::YsqlConnMgrSupervisor(
    const YsqlConnMgrConf& conf, key_t stat_shm_key,
    YsqlConnMgrWrapper::PgProcessStartWaiter pg_start_waiter)
    : ProcessSupervisor(conf.cgroup),
      conf_(conf),
      stat_shm_key_(stat_shm_key),
      pg_start_waiter_(std::move(pg_start_waiter)) {}

std::shared_ptr<ProcessWrapper> YsqlConnMgrSupervisor::CreateProcessWrapper() {
  return std::make_shared<YsqlConnMgrWrapper>(conf_, stat_shm_key_, pg_start_waiter_);
}

void YsqlConnMgrSupervisor::UpdateAndReloadConfig() {
  std::lock_guard lock(mtx_);
  if (process_wrapper_) {
    const Status status = process_wrapper_->UpdateAndReloadConfig();
    if (!status.ok()) {
      LOG(ERROR) << "Failed to update and reload config: " << status;
    }
  }
}

Status YsqlConnMgrSupervisor::RegisterReloadConfigCallback(const void* flag_ptr) {
  flag_callbacks_.emplace_back(VERIFY_RESULT(RegisterFlagUpdateCallback(
      flag_ptr, "ReloadConnMgrConfig",
      std::bind(&YsqlConnMgrSupervisor::UpdateAndReloadConfig, this))));
  return Status::OK();
}

Status YsqlConnMgrSupervisor::RegisterFlagChangeNotifications() {
  DeregisterFlagChangeNotifications();

  std::vector<google::CommandLineFlagInfo> flags;
  google::GetAllFlags(&flags);
  for (const auto& flag : flags) {
    std::unordered_set<FlagTag> tags;
    GetFlagTags(flag.name, &tags);
    if (tags.contains(FlagTag::kConnMgr)) {
      RETURN_NOT_OK(RegisterReloadConfigCallback(flag.flag_ptr));
    }
  }

  return Status::OK();
}

void YsqlConnMgrSupervisor::DeregisterFlagChangeNotifications() {
  for (auto& callback : flag_callbacks_) {
    callback.Deregister();
  }
  flag_callbacks_.clear();
}

Status YsqlConnMgrSupervisor::PrepareForStart() { return RegisterFlagChangeNotifications(); }

void YsqlConnMgrSupervisor::PrepareForStop() { DeregisterFlagChangeNotifications(); }

Status YsqlConnMgrSupervisor::StartIfNotStarted() {
  if (started_) {
    return Status::OK();
  }
  started_ = true;
  return ProcessSupervisor::Restart();
}

}  // namespace ysql_conn_mgr_wrapper
}  // namespace yb
