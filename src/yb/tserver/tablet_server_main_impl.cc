// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.
//
// The following only applies to changes made to this file as part of YugabyteDB development.
//
// Portions Copyright (c) YugabyteDB, Inc.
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
//

#include "yb/tserver/tablet_server_main_impl.h"

#include <chrono>
#include <iostream>

#include "yb/common/llvm_profile_dumper.h"
#include "yb/common/termination_monitor.h"

#include "yb/consensus/consensus_queue.h"
#include "yb/consensus/log_util.h"

#include "yb/docdb/docdb_pgapi.h"

#include "yb/rocksutil/rocksdb_encrypted_file_factory.h"

#include "yb/rpc/io_thread_pool.h"
#include "yb/rpc/scheduler.h"
#include "yb/rpc/secure.h"
#include "yb/rpc/secure_stream.h"

#include "yb/server/skewed_clock.h"

#include "yb/tserver/factory.h"
#include "yb/tserver/metrics_snapshotter.h"
#include "yb/tserver/server_main_util.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/tserver_call_home.h"
#include "yb/tserver/tserver_cgroup_manager.h"
#include "yb/tserver/tserver_shared_mem.h"

#include "yb/util/cgroups.h"
#include "yb/util/enums.h"
#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/main_util.h"
#include "yb/util/mem_tracker.h"
#include "yb/util/port_picker.h"
#include "yb/util/result.h"
#include "yb/util/scope_exit.h"
#include "yb/util/size_literals.h"
#include "yb/util/status_log.h"
#include "yb/util/thread.h"
#include "yb/util/ulimit_util.h"
#include "yb/util/debug/trace_event.h"
#include "yb/util/net/net_util.h"

#include "yb/yql/cql/cqlserver/cql_server.h"
#include "yb/yql/pgwrapper/pg_wrapper.h"
#include "yb/yql/process_wrapper/process_wrapper.h"
#include "yb/yql/redis/redisserver/redis_server.h"
#include "yb/yql/ysql_conn_mgr_wrapper/ysql_conn_mgr_wrapper.h"
#include "yb/yql/dist_rag_wrapper/dist_rag_wrapper.h"

using std::string;
using namespace std::placeholders;

using yb::redisserver::RedisServer;
using yb::redisserver::RedisServerOptions;

using yb::cqlserver::CQLServer;
using yb::cqlserver::CQLServerOptions;

using yb::pgwrapper::PgProcessConf;
using yb::pgwrapper::PgSupervisor;

using namespace yb::size_literals;  // NOLINT
using namespace std::chrono_literals;

DEFINE_NON_RUNTIME_bool(start_redis_proxy, false,
    "Starts a redis proxy along with the tablet server");


DEFINE_NON_RUNTIME_bool(enable_pg_dist_rag_service, false,
    "Enable the Distributed RAG service.");

DEFINE_NON_RUNTIME_bool(start_cql_proxy, true, "Starts a CQL proxy along with the tablet server");
DEFINE_NON_RUNTIME_string(cql_proxy_broadcast_rpc_address, "",
              "RPC address to broadcast to other nodes. This is the broadcast_address used in the"
                  " system.local table");

DECLARE_string(rpc_bind_addresses);
DECLARE_bool(callhome_enabled);
DECLARE_int32(webserver_port);
DECLARE_int32(logbuflevel);
DECLARE_int32(stderrthreshold);

DECLARE_string(redis_proxy_bind_address);
DECLARE_int32(redis_proxy_webserver_port);

DECLARE_string(cql_proxy_bind_address);
DECLARE_int32(cql_proxy_webserver_port);

DECLARE_string(pgsql_proxy_bind_address);

DECLARE_int64(remote_bootstrap_rate_limit_bytes_per_sec);

DECLARE_string(ysql_hba_conf);
DECLARE_string(metric_node_name);
DECLARE_bool(enable_ysql_conn_mgr);
DECLARE_bool(enable_ysql);
DECLARE_bool(start_pgsql_proxy);
DECLARE_bool(enable_ysql_conn_mgr_stats);
DECLARE_bool(ysql_conn_mgr_full_tls_handshake);
DECLARE_uint32(ysql_conn_mgr_port);


namespace yb {
namespace tserver {

const auto kShutdownGraceTimeBeforeDumpingStackThreads = MonoDelta::FromSeconds(30);

Result<std::unique_ptr<ysql_conn_mgr_wrapper::YsqlConnMgrSupervisor>> CreateYsqlConnMgrSupervisor(
    TabletServer& tablet_server, const TabletServerOptions& tablet_server_options,
    PgSupervisor& pg_supervisor, bool start_paused) {
  LOG(INFO) << "Starting Ysql Connection Manager on port " << FLAGS_ysql_conn_mgr_port;
  ysql_conn_mgr_wrapper::YsqlConnMgrConf ysql_conn_mgr_conf =
      ysql_conn_mgr_wrapper::YsqlConnMgrConf(tablet_server_options.fs_opts.data_paths.front());
  ysql_conn_mgr_conf.set_yb_tserver_key(tablet_server.GetSharedMemoryPostgresAuthKey());

  RETURN_NOT_OK(
      ysql_conn_mgr_conf.SetSslConf(tablet_server.options(), *tablet_server.fs_manager()));
#ifdef __linux__
  ysql_conn_mgr_conf.cgroup = TServerCgroupManager::SystemHighCgroup();
#endif

  // Construct the config file for the Ysql Connection Manager process.
  const auto conn_mgr_shmem_key =
      FLAGS_enable_ysql_conn_mgr_stats ? pg_supervisor.GetYsqlConnManagerStatsShmkey() : 0;
  auto ysql_conn_mgr_supervisor = std::make_unique<ysql_conn_mgr_wrapper::YsqlConnMgrSupervisor>(
      ysql_conn_mgr_conf, conn_mgr_shmem_key, [pg_supervisor = &pg_supervisor](MonoDelta timeout) {
        return pg_supervisor->WaitForProcessStartAfterLastRestart(timeout);
      });

  // The ssl_* values reach conn mgr through ysql_pg.conf, which PgSupervisor writes. Set the
  // callback before conn mgr starts, so that no change made after conn mgr reads the file is lost.
  auto clear_reload_callback = CancelableScopeExit([&pg_supervisor] {
    pg_supervisor.SetReloadCallback(nullptr);
  });
  if (FLAGS_ysql_conn_mgr_full_tls_handshake) {
    pg_supervisor.SetReloadCallback(
        [conn_mgr_supervisor = ysql_conn_mgr_supervisor.get()](pgwrapper::PgReloadType type) {
          switch (type) {
            case pgwrapper::PgReloadType::kPgConfCsvChanged:
              conn_mgr_supervisor->RereadPgConfAndReloadConfig();
              return;
            case pgwrapper::PgReloadType::kCertificatesReloaded:
              conn_mgr_supervisor->ReloadConfig();
              return;
          }
          FATAL_INVALID_ENUM_VALUE(pgwrapper::PgReloadType, type);
        });
  }

  if (start_paused) {
    RETURN_NOT_OK(ysql_conn_mgr_supervisor->InitPaused());
  } else {
    RETURN_NOT_OK(ysql_conn_mgr_supervisor->Start());
  }
  tablet_server.RegisterConnectionManagerRestarter(std::bind(
      &ysql_conn_mgr_wrapper::YsqlConnMgrSupervisor::StartIfNotStarted,
      ysql_conn_mgr_supervisor.get()));

  // Set the shared memory key for tserver so it can access stats as well.
  tablet_server.SetYsqlConnMgrStatsShmemKey(conn_mgr_shmem_key);

  clear_reload_callback.Cancel();
  return std::move(ysql_conn_mgr_supervisor);
}

void SetProxyAddress(std::string* flag, const std::string& name,
  uint16_t port, bool override_port = false) {
  if (flag->empty() || override_port) {
    std::vector<HostPort> bind_addresses;
    Status status;
    if (flag->empty()) {
      // If the flag is empty, we set ip address to the default rpc bind address.
      status = HostPort::ParseStrings(FLAGS_rpc_bind_addresses, 0, &bind_addresses);
      LOG_IF(DFATAL, !status.ok()) << "Bad public IPs " << FLAGS_rpc_bind_addresses << ": "
             << status;
    } else {
      // If override_port is true, we keep the existing ip addresses and just change the port.
      status = HostPort::ParseStrings(*flag, 0, &bind_addresses);
      LOG_IF(DFATAL, !status.ok()) << "Bad public IPs " << *flag << ": " << status;
    }
    if (!bind_addresses.empty()) {
      for (auto& addr : bind_addresses) {
        addr.set_port(port);
      }
      *flag = HostPort::ToCommaSeparatedString(bind_addresses);
      LOG(INFO) << "Reset " << name << " bind address to " << *flag;
    }
  }
}

// Helper function to set the proxy rpc addresses based on rpc_bind_addresses.
void SetProxyAddresses() {
  LOG(INFO) << "Using parsed rpc = " << FLAGS_rpc_bind_addresses;
  SetProxyAddress(&FLAGS_redis_proxy_bind_address, "YEDIS", RedisServer::kDefaultPort);
  SetProxyAddress(&FLAGS_cql_proxy_bind_address, "YCQL", CQLServer::kDefaultPort);
  if (!FLAGS_enable_ysql_conn_mgr) {
    SetProxyAddress(&FLAGS_pgsql_proxy_bind_address, "YSQL", PgProcessConf::kDefaultPort);
    return;
  }

  // Pick a random for postgres if not provided or clashig with 5433
  PortPicker pp;
  uint16_t freeport = pp.AllocateFreePort();
  if (!FLAGS_pgsql_proxy_bind_address.empty()) {
    std::vector<HostPort> bind_addresses;
    Status status = HostPort::ParseStrings(FLAGS_pgsql_proxy_bind_address, 0, &bind_addresses);
    LOG_IF(DFATAL, !status.ok())
    << "Bad pgsql_proxy_bind_address " << FLAGS_pgsql_proxy_bind_address << ": " << status;
    for (const auto& addr : bind_addresses) {
      // Flag validator PostgresAndYsqlConnMgrPortValidator ensures that the pg port and conn mgr
      // port are either both PgProcessConf::kDefaultPort, or are different.
      // Fixup the pg port so that the ports do not conflict.
      if (addr.port() == FLAGS_ysql_conn_mgr_port) {
        const auto preferred_port = PgProcessConf::kDefaultPortWithConnMgr;
        if (addr.port() != preferred_port) {
          LOG(INFO) << "The connection manager and backend db ports are conflicting on "
                << addr.port() << ". Trying port " << preferred_port << " for backend db.";
          Endpoint preferred_sock_addr(boost::asio::ip::address_v4::loopback(), preferred_port);
          Socket preferred_sock;
          Status preferred_status = preferred_sock.Init(0);
          if (preferred_status.ok() && preferred_sock.Bind(preferred_sock_addr, false).ok()) {
            LOG(INFO) << "Successfully bound to port " << preferred_port << " for backend db.";
            SetProxyAddress(&FLAGS_pgsql_proxy_bind_address, "YSQL", preferred_port, true);
            break;
          }
        }

        LOG(INFO) << "The connection manager and backend db ports are conflicting on "
        << addr.port() << ". Assigning a random available port: " << freeport <<
        " to backend db and " << PgProcessConf::kDefaultPort << " to the connection manager";
        SetProxyAddress(&FLAGS_pgsql_proxy_bind_address, "YSQL", freeport, true);
        break;
      }
    }
  }

  yb::HostPort postgres_address;
  CHECK_OK(postgres_address.ParseString(FLAGS_pgsql_proxy_bind_address, freeport));
  LOG(INFO) << "ysql connection manager is enabled";
  LOG(INFO) << "Using pgsql_proxy_bind_address = " << FLAGS_pgsql_proxy_bind_address;
  LOG(INFO) << "Using ysql_connection_manager port = " << FLAGS_ysql_conn_mgr_port;
}

// Runs the IO service in a loop until it is stopped. Invokes trigger_termination_fn if there is an
// error and the IO service has not been stopped.
void RunIOService(
    std::function<void()> trigger_termination_fn, boost::asio::io_service* io_service) {
  // Runs forever unless there is some error or explicitly stopped.
  boost::system::error_code ec;
  io_service->run(ec);

  if (!io_service->stopped()) {
    LOG(WARNING) << "Stopping process as IO service run failed: " << ec;
    trigger_termination_fn();
  }
}

struct Services {
  std::unique_ptr<TerminationMonitor> termination_monitor;
  std::unique_ptr<TabletServer> tablet_server;
  std::unique_ptr<TserverCallHome> call_home;
  std::unique_ptr<PgSupervisor> pg_supervisor;
  std::unique_ptr<ysql_conn_mgr_wrapper::YsqlConnMgrSupervisor> ysql_conn_mgr_supervisor;
  std::unique_ptr<RedisServer> redis_server;
  std::unique_ptr<CQLServer> cql_server;
  std::unique_ptr<boost::asio::io_service> io_service;
  scoped_refptr<Thread> io_service_thread;
  std::unique_ptr<LlvmProfileDumper> llvm_profile_dumper;
  std::unique_ptr<DistRagServiceSupervisor> dist_rag_service_supervisor;
};

// StartServices borrows its output as a reference so that the Services object is not allocated
// locally inside StartServices. This way partially initialized services do not have their
// destructors called if StartServices returns early due to an error.
Status StartServices(Services& services) {
  Cgroup* system_high_cgroup = nullptr;
#ifdef __linux__
  system_high_cgroup = TServerCgroupManager::SystemHighCgroup();
#endif

  services.termination_monitor = TerminationMonitor::Create(system_high_cgroup);

  SetProxyAddresses();

  auto tablet_server_options = VERIFY_RESULT(TabletServerOptions::CreateTabletServerOptions());
  Factory factory;

  services.tablet_server = factory.CreateTabletServer(tablet_server_options);
  // ----------------------------------------------------------------------------------------------
  // Starting to instantiate servers
  // ----------------------------------------------------------------------------------------------

  LOG(INFO) << "Initializing tablet server...";
  RETURN_NOT_OK(services.tablet_server->Init());
  LOG(INFO) << "Starting tablet server...";
  UlimitUtil::InitUlimits();
  LOG(INFO) << "ulimit cur(max)..." << UlimitUtil::GetUlimitInfo();
  RETURN_NOT_OK(services.tablet_server->Start());
  LOG(INFO) << "Tablet server successfully started.";

  services.tablet_server->SharedObject()->SetPid(getpid());

  // Set the locale to match the YB PG defaults. This should be kept in line with
  // the locale set in the initdb process (setlocales)
  setlocale(LC_ALL, "en_US.UTF-8");
  setlocale(LC_COLLATE, "C");

  services.call_home = std::make_unique<TserverCallHome>(services.tablet_server.get());
  services.call_home->ScheduleCallHome();

  bool pg_starts_paused = false;
  bool ysql_enabled = FLAGS_start_pgsql_proxy || FLAGS_enable_ysql;
  if (ysql_enabled) {
    auto pg_process_conf_result = PgProcessConf::CreateValidateAndRunInitDb(
        FLAGS_pgsql_proxy_bind_address,
        tablet_server_options.fs_opts.data_paths.front() + "/pg_data");
    RETURN_NOT_OK(pg_process_conf_result);
    RETURN_NOT_OK(docdb::DocPgInit(pgwrapper::PgWrapper::GetPostgresExecutablePath()));
    auto& pg_process_conf = *pg_process_conf_result;
    pg_process_conf.master_addresses = tablet_server_options.master_addresses_flag;
    RETURN_NOT_OK(pg_process_conf.SetSslConf(
        services.tablet_server->options(), *services.tablet_server->fs_manager()));
    pg_process_conf.cgroup = system_high_cgroup;

    LOG(INFO) << "Starting PostgreSQL server listening on " << pg_process_conf.listen_addresses
              << ", port " << pg_process_conf.pg_port;

    services.pg_supervisor =
        std::make_unique<PgSupervisor>(pg_process_conf, services.tablet_server.get());
    pg_starts_paused = services.pg_supervisor->starts_paused();
  }

  // A paused connection manager is started along with PG by TabletServer::RestartPG, so it must be
  // registered before PG's first start.  An unpaused one waits, at startup, for PG to have started.
  if (FLAGS_enable_ysql_conn_mgr && pg_starts_paused) {
    services.ysql_conn_mgr_supervisor = VERIFY_RESULT(CreateYsqlConnMgrSupervisor(
        *services.tablet_server, tablet_server_options, *services.pg_supervisor,
        /*start_paused=*/true));
  }
  if (ysql_enabled) {
    RETURN_NOT_OK(services.pg_supervisor->StartAndMaybePause());
  }
  if (FLAGS_enable_ysql_conn_mgr && !pg_starts_paused) {
    services.ysql_conn_mgr_supervisor = VERIFY_RESULT(CreateYsqlConnMgrSupervisor(
        *services.tablet_server, tablet_server_options, *services.pg_supervisor,
        /*start_paused=*/false));
  }
  if (ysql_enabled) {
    RETURN_NOT_OK(services.tablet_server->StartYSQLLeaseRefresher());
  }

  if (FLAGS_start_redis_proxy) {
    RedisServerOptions redis_server_options;
    redis_server_options.rpc_opts.rpc_bind_addresses = FLAGS_redis_proxy_bind_address;
    redis_server_options.webserver_opts.port = FLAGS_redis_proxy_webserver_port;
    redis_server_options.master_addresses_flag = tablet_server_options.master_addresses_flag;
    redis_server_options.SetMasterAddresses(tablet_server_options.GetMasterAddresses());
    redis_server_options.dump_info_path =
        (tablet_server_options.dump_info_path.empty()
              ? ""
              : tablet_server_options.dump_info_path + "-redis");
    services.redis_server.reset(
        new RedisServer(redis_server_options, services.tablet_server.get()));
    LOG(INFO) << "Starting redis server...";
    RETURN_NOT_OK(services.redis_server->Start());
    LOG(INFO) << "Redis server successfully started.";
  }

  scoped_refptr<Thread> io_service_thread;
  if (FLAGS_start_cql_proxy) {
    CQLServerOptions cql_server_options;
    cql_server_options.rpc_opts.rpc_bind_addresses = FLAGS_cql_proxy_bind_address;
    cql_server_options.broadcast_rpc_address = FLAGS_cql_proxy_broadcast_rpc_address;
    cql_server_options.webserver_opts.port = FLAGS_cql_proxy_webserver_port;
    cql_server_options.master_addresses_flag = tablet_server_options.master_addresses_flag;
    cql_server_options.SetMasterAddresses(tablet_server_options.GetMasterAddresses());
    cql_server_options.dump_info_path =
        (tablet_server_options.dump_info_path.empty()
              ? ""
              : tablet_server_options.dump_info_path + "-cql");

    services.io_service = std::make_unique<boost::asio::io_service>();
    services.cql_server = factory.CreateCQLServer(
        cql_server_options, services.io_service.get(), services.tablet_server.get());
    LOG(INFO) << "Starting CQL server...";
    RETURN_NOT_OK(services.cql_server->Start());
    LOG(INFO) << "CQL server successfully started.";

    auto termination_monitor_p = services.termination_monitor.get();
    RETURN_NOT_OK(Thread::Create(
        "io_service", "loop", &RunIOService,
        [termination_monitor_p]() { termination_monitor_p->Terminate(); },
        services.io_service.get(), &services.io_service_thread));
  }

  if (FLAGS_enable_pg_dist_rag_service) {
    LOG(INFO) << "Starting Distributed RAG Service...";

    services.dist_rag_service_supervisor =
        std::make_unique<DistRagServiceSupervisor>(
            *services.tablet_server);

    RETURN_NOT_OK(services.dist_rag_service_supervisor->Start());
  }

  services.llvm_profile_dumper = std::make_unique<LlvmProfileDumper>();
  return services.llvm_profile_dumper->Start();
}

Status ShutdownServicesImpl(Services& services) {
  services.llvm_profile_dumper.reset();

  if (services.io_service) {
    services.io_service->stop();
    if (services.io_service_thread) {
      RETURN_NOT_OK(ThreadJoiner(services.io_service_thread.get()).Join());
    }
  }

  if (services.cql_server) {
    LOG(WARNING) << "Stopping CQL server";
    services.cql_server->Shutdown();
  }

  if (services.redis_server) {
    LOG(WARNING) << "Stopping Redis server";
    services.redis_server->Shutdown();
  }

  // We must stop the pg backend supervisor before shutting down the tserver.
  // Otherwise the tserver could give up its lease while it continues to server queries.
  if (services.pg_supervisor) {
    LOG(WARNING) << "Stopping PostgreSQL";
    services.pg_supervisor->SetReloadCallback(nullptr);
    services.pg_supervisor->Stop();
  }

  if (services.ysql_conn_mgr_supervisor) {
    LOG(WARNING) << "Stopping Ysql Connection Manager process";
    services.ysql_conn_mgr_supervisor->Stop();
  }

  if (services.dist_rag_service_supervisor) {
    LOG(WARNING) << "Stopping Distributed RAG Service";
    services.dist_rag_service_supervisor->Stop();
  }

  if (services.call_home) {
    services.call_home->Shutdown();
  }

  LOG(WARNING) << "Stopping Tablet server";
  services.tablet_server->Shutdown();
  return Status::OK();
}

Status ShutdownServices(Services& services) {
  auto shutdown_thread =
      VERIFY_RESULT(Thread::Make("shutdown_thread", "shutdown_thread", [&services]() {
        WARN_NOT_OK(ShutdownServicesImpl(services), "Failed to shut down services");
      }));
  auto status = ThreadJoiner(shutdown_thread.get())
                    .give_up_after(kShutdownGraceTimeBeforeDumpingStackThreads)
                    .Join();
  if (!status.ok()) {
    std::stringstream ss;
    RenderAllThreadStacks(ss);
    LOG(INFO) << "Tablet server services failed to shut down in time, dumping all thread stacks:\n"
              << ss.str();
  }
  return ThreadJoiner(shutdown_thread.get()).Join();
}

int TabletServerMain(int argc, char** argv) {
#ifndef NDEBUG
  HybridTime::TEST_SetPrettyToString(true);
#endif

  // Reset some default values before parsing gflags.
  FLAGS_rpc_bind_addresses = Format("0.0.0.0:$0",
                                    TabletServer::kDefaultPort);
  FLAGS_webserver_port = TabletServer::kDefaultWebPort;
  FLAGS_redis_proxy_webserver_port = RedisServer::kDefaultWebPort;
  FLAGS_cql_proxy_webserver_port = CQLServer::kDefaultWebPort;

  string host_name;
  if (GetHostname(&host_name).ok()) {
    FLAGS_metric_node_name = Format("$0:$1", host_name, TabletServer::kDefaultWebPort);
  } else {
    LOG(INFO) << "Failed to get tablet's host name, keeping default metric_node_name";
  }

  LOG_AND_RETURN_FROM_MAIN_NOT_OK(MasterTServerParseFlagsAndInit(
      TabletServerOptions::kServerType, /*is_master=*/false, &argc, &argv));

#ifdef __linux__
  if (TServerCgroupManagementEnabled()) {
    LOG_AND_RETURN_FROM_MAIN_NOT_OK(TServerCgroupManager::CgroupManagementInit(
        /*is_tserver=*/true));
  }
#endif

  Services services;
  LOG_AND_RETURN_FROM_MAIN_NOT_OK(StartServices(services));

  services.termination_monitor->WaitForTermination();

  LOG_AND_RETURN_FROM_MAIN_NOT_OK(ShutdownServices(services));

  // Best effort flush of log without any mutex.
  google::FlushLogFilesUnsafe(0);
  return EXIT_SUCCESS;
}

}  // namespace tserver
}  // namespace yb
