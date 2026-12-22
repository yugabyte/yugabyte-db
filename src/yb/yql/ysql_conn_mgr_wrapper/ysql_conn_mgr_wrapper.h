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

#include "yb/yql/process_wrapper/common_config.h"
#include "yb/yql/process_wrapper/process_wrapper.h"

#include "yb/util/flags/flags_callback.h"
#include "yb/util/net/net_util.h"
#include "yb/util/strongly_typed_bool.h"

namespace yb {

namespace tserver {

class TabletServerIf;

}  // namespace tserver


// YsqlConnMgrWrapper: managing one instance of a Ysql Connection Manager child process
namespace ysql_conn_mgr_wrapper {

// Whether to read ysql_pg.conf again rather than use the values cached from the last read.
YB_STRONGLY_TYPED_BOOL(RereadPgConf);

class YsqlConnMgrConf : public ProcessWrapperCommonConfig {
 public:
  explicit YsqlConnMgrConf(const std::string& data_path);

  // The first call always reads ysql_pg.conf.
  Result<std::string> CreateYsqlConnMgrConfigAndGetPath(RereadPgConf reread_pg_conf);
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
      const YsqlConnMgrConf& conf, key_t stat_shm_key, PgProcessStartWaiter pg_start_waiter);
  Status PreflightCheck() override;
  Status Start() override;
  Status UpdateAndReloadConfig(RereadPgConf reread_pg_conf);

 private:
  std::string GetYsqlConnMgrExecutablePath();
  YsqlConnMgrConf conf_;
  key_t stat_shm_key_;
  PgProcessStartWaiter pg_start_waiter_;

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

  // For a conn mgr flag change: uses the cached ysql_pg.conf values, so that a broken file does not
  // block the change.
  void UpdateAndReloadConfig() EXCLUDES(mtx_);

  // For a rewritten ysql_pg.conf. Reloads even if no value changed, because the files behind the
  // same paths may have.
  void RereadPgConfAndReloadConfig() EXCLUDES(mtx_);

  // For replaced certificates: only signals Odyssey. The paths in its config are unchanged, and a
  // broken ysql_pg.conf must not block a certificate rotation.
  void ReloadConfig() EXCLUDES(mtx_);

  Status StartIfNotStarted();

 private:
  void DoUpdateAndReloadConfig(RereadPgConf reread_pg_conf) EXCLUDES(mtx_);
  Status RegisterFlagChangeNotifications() REQUIRES(mtx_);
  Status RegisterReloadConfigCallback(const void* flag_ptr) REQUIRES(mtx_);
  void DeregisterFlagChangeNotifications() REQUIRES(mtx_);

  void PrepareForStop() REQUIRES(mtx_) override;
  Status PrepareForStart() REQUIRES(mtx_) override;

  YsqlConnMgrConf conf_;
  key_t stat_shm_key_;
  YsqlConnMgrWrapper::PgProcessStartWaiter pg_start_waiter_;
  std::vector<FlagCallbackRegistration> flag_callbacks_ GUARDED_BY(mtx_);
  std::string GetProcessName() override {
    return "Ysql Connection Manager";
  }
  bool started_ = false;
};

}  // namespace ysql_conn_mgr_wrapper
}  // namespace yb
