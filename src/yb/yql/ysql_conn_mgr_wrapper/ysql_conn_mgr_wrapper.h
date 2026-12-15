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

#pragma once

#include <atomic>
#include <memory>

#include "yb/yql/process_wrapper/common_config.h"
#include "yb/yql/process_wrapper/process_wrapper.h"

#include "yb/util/flags/flags_callback.h"
#include "yb/util/net/net_util.h"

namespace yb {

namespace tserver {

class TabletServerIf;

}  // namespace tserver


// YsqlConnMgrWrapper: managing one instance of a Ysql Connection Manager child process
namespace ysql_conn_mgr_wrapper {

class YsqlConnMgrConf : public ProcessWrapperCommonConfig {
 public:
  explicit YsqlConnMgrConf(const std::string& data_path);

  Result<std::string> CreateYsqlConnMgrConfigAndGetPath();
  void set_yb_tserver_key(uint64_t tserver_key);
  uint64_t yb_tserver_key();

 private:
  const std::string conf_file_name_ = "ysql_conn_mgr.conf";
  std::string data_dir_;
  std::string pid_file_;
  std::string pg_data_dir_;
  std::string log_dir_;
  std::string ysql_pgconf_file_;
  std::string quantiles_ = "0.99,0.95,0.5";
  HostPort postgres_address_;
  uint64_t yb_tserver_key_;
  // Configuration set from flags and reading the pg conf file. Lazily initialized when
  // CreateYsqlConnMgrConfigAndGetPath is called the first time.
  struct CachedConf {
    uint16_t global_pool_size = 10;
    uint16_t control_connection_pool_size;
    int ysql_max_connections = 0;
    std::map<std::string, std::string> pg_config_map = {};
  };
  std::optional<CachedConf> conf_;

  uint num_resolver_threads_ = 1;
  bool log_debug_ = false;
  bool log_session_ = false;
  bool log_query_ = false;
  bool log_stats_ = false;

  Status UpdateConfigFromGFlags();
  Status UpdateConfigFromYsqlPgConf();
  std::string GetBindAddress();
  Status AddSslConfig(std::map<std::string, std::string>& ysql_conn_mgr_configs);
  void UpdateLogSettings(const std::string& log_settings_str);
};

class YsqlConnMgrWrapper : public yb::ProcessWrapper {
 public:
  using PgProcessStartWaiter = std::function<Status(MonoDelta)>;

  YsqlConnMgrWrapper(
      const YsqlConnMgrConf& conf, key_t stat_shm_key, PgProcessStartWaiter pg_start_waiter,
      int stat_shmid, std::shared_ptr<const std::atomic<bool>> stats_shm_removed);
  Status PreflightCheck() override;
  Status Start() override;

 private:
  std::string GetYsqlConnMgrExecutablePath();
  Status MarkStatsSlotsFree();
  Status CheckStatsShmNotRemoved() const;
  YsqlConnMgrConf conf_;
  key_t stat_shm_key_;
  PgProcessStartWaiter pg_start_waiter_;
  const int stat_shmid_;
  const std::shared_ptr<const std::atomic<bool>> stats_shm_removed_;

  Status ReloadConfig() override;
  Status UpdateAndReloadConfig() override;
};

// YsqlConnMgrSupervisor: monitoring a Ysql Connection Manager child process
// and restarting if needed.
class YsqlConnMgrSupervisor : public yb::ProcessSupervisor {
 public:
  YsqlConnMgrSupervisor(
      const YsqlConnMgrConf& conf, key_t stat_shm_key,
      YsqlConnMgrWrapper::PgProcessStartWaiter pg_start_waiter = {});
  ~YsqlConnMgrSupervisor() {}


  std::shared_ptr<ProcessWrapper> CreateProcessWrapper() override;
  void UpdateAndReloadConfig();
  Status StartIfNotStarted();

  // The tserver calls this right before it removes the stats segment. No connection manager is
  // started after that: it would look the segment up by its key, which another tserver on the
  // host may have taken by then.
  void SetStatsShmRemoved() { *stats_shm_removed_ = true; }

 private:
  Status RegisterFlagChangeNotifications() REQUIRES(mtx_);
  Status RegisterReloadConfigCallback(const void* flag_ptr) REQUIRES(mtx_);
  void DeregisterFlagChangeNotifications() REQUIRES(mtx_);

  void PrepareForStop() REQUIRES(mtx_) override;
  Status PrepareForStart() REQUIRES(mtx_) override;

  YsqlConnMgrConf conf_;
  key_t stat_shm_key_;
  // Resolved from the key when the tserver starts. The key is certain to name this tserver's
  // segment only until the tserver removes it; the id names that segment and no other.
  const int stat_shmid_;
  const std::shared_ptr<std::atomic<bool>> stats_shm_removed_ =
      std::make_shared<std::atomic<bool>>(false);
  YsqlConnMgrWrapper::PgProcessStartWaiter pg_start_waiter_;
  std::vector<FlagCallbackRegistration> flag_callbacks_ GUARDED_BY(mtx_);
  std::string GetProcessName() override {
    return "Ysql Connection Manager";
  }
  bool started_ = false;
};

}  // namespace ysql_conn_mgr_wrapper
}  // namespace yb
