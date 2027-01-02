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
//

#include "yb/integration-tests/upgrade-tests/upgrade_test_base.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <tuple>
#include <utility>

#include <boost/algorithm/string/trim.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/xml_parser.hpp>
#include <boost/regex.hpp>

#include <gtest/gtest.h>

#include "yb/gutil/walltime.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/debug.h"
#include "yb/util/env_util.h"
#include "yb/util/scope_exit.h"
#include "yb/common/version_info.h"
#include "yb/util/status_format.h"
#include "yb/util/stol_utils.h"
#include "yb/yql/pgwrapper/libpq_utils.h"

#include "yb/server/server_base.pb.h"
#include "yb/server/server_base.proxy.h"

#include "yb/master/master_admin.pb.h"
#include "yb/master/master_admin.proxy.h"
#include "yb/master/master_defaults.h"

using namespace std::literals;

namespace yb {

namespace {

const MonoDelta kRpcTimeout = 20s * kTimeMultiplier;

// Shorter than the 10s default, but still longer than the default heartbeat interval, so every
// daemon usually gets a new config before it is applied.
const uint32_t kAutoFlagsApplyDelayMs = 2000;

// Fastdebug builds run against a fastdebug build of the old version when builds.xml has one, so
// that the old version's DCHECKs and PG assertions run too. Otherwise the old version is a release
// build: debug builds are on-disk compatible with release builds, and a debug (-O0) build of the
// old version makes the tests several times slower.
bool UseFastdebugOldVersion(const BuildInfo& info) {
#if defined(FASTDEBUG) && defined(__linux__) && defined(__x86_64__)
  return !info.linux_fastdebug_x86_url.empty();
#else
  return false;
#endif
}

// Returns the URL for the current os platform. Returns empty string if a valid URL does not exist.
std::string GetRelevantUrl(const BuildInfo& info) {
  if (UseFastdebugOldVersion(info)) {
    return info.linux_fastdebug_x86_url;
  }
#if defined(__APPLE__) && defined(__aarch64__)
  return info.darwin_release_arm64_url;
#elif defined(__linux__) && defined(__x86_64__)
  return info.linux_release_x86_url;
#elif defined(__linux__) && defined(__aarch64__)
  return info.linux_release_aarch64_url;
#endif

  return "";
}

Status RunCommand(const std::vector<std::string>& args) {
  LOG(INFO) << "Execute: " << AsString(args);
  return Subprocess::Call(args);
}

// Get the value of the key from the xml node as a string, and trims the value.
template <typename T>
std::string GetXmlPathAsString(const T& node, const std::string& key) {
  auto value = node.template get<std::string>(key);
  boost::trim(value);
  return value;
}

// Same as GetXmlPathAsString, but returns an empty string if the key does not exist.
template <typename T>
std::string GetOptionalXmlPathAsString(const T& node, const std::string& key) {
  auto value = node.template get_optional<std::string>(key);
  if (!value) {
    return "";
  }
  boost::trim(*value);
  return *value;
}

// Gets the build info for the given version from the builds.xml file.
Result<BuildInfo> GetBuildInfoForVersion(const std::string& version) {
  const auto sub_dir = "upgrade_test_builds";
  const auto build_file_xml =
      JoinPathSegments(env_util::GetRootDir(sub_dir), sub_dir, "builds.xml");

  LOG(INFO) << "Reading build info from " << build_file_xml;

  try {
    boost::property_tree::ptree pt;
    boost::property_tree::xml_parser::read_xml(build_file_xml, pt);
    for (const auto& [_, node] : pt.get_child("builds")) {
      if (GetXmlPathAsString(node, "<xmlattr>.version") == version) {
        BuildInfo build_info;
        build_info.version = version;
        build_info.build_number = GetXmlPathAsString(node, "build_number");
        build_info.linux_release_x86_url = GetXmlPathAsString(node, "linux_release_x86");
        build_info.linux_fastdebug_x86_url =
            GetOptionalXmlPathAsString(node, "linux_fastdebug_x86");
        build_info.linux_release_aarch64_url = GetXmlPathAsString(node, "linux_release_aarch64");
        build_info.darwin_release_arm64_url = GetXmlPathAsString(node, "darwin_release_arm64");
        return build_info;
      }
    }
  } catch (const std::exception& e) {
    return STATUS_FORMAT(NotFound, "Failed to parse build file $0: $1", build_file_xml, e.what());
  }

  return STATUS_FORMAT(
      NotFound, "Build info for version $0 not found in $1", version, build_file_xml);
}

// Tarballs of old versions and their extracted copies. Like the thirdparty and toolchain caches in
// /opt/yb-build, this persists across builds and is shared by every build tree and user on the
// machine. Jenkins workers unpack a fresh build tree for every build, so a cache in the build tree
// made almost every upgrade test extract the tarball again.
const std::string kDownloadDir = "/opt/yb-build/db-upgrade";
// Same directory as the locks of the thirdparty and toolchain downloads.
const std::string kDownloadLocksDir = "/tmp/yb_download_locks";

// Creates `dir` if missing and lets every user create files in it. Changing the mode of a directory
// that another user owns fails, which is fine: that user already shared it.
Status CreateSharedDirIfMissing(Env* env, const std::string& dir) {
  RETURN_NOT_OK(env_util::CreateDirIfMissing(env, dir));
  chmod(dir.c_str(), 0777);
  return Status::OK();
}

// Locks `path`, creating it writable by every user so that other users can lock it too.
Result<FileLock*> LockSharedFile(Env* env, const std::string& path) {
  const int fd = open(path.c_str(), O_RDWR | O_CREAT, 0666);
  if (fd >= 0) {
    fchmod(fd, 0666);
    close(fd);
  }
  FileLock* lock = nullptr;
  const auto start = MonoTime::Now();
  while (!env->LockFile(path, &lock, /*recursive_lock_ok=*/false).ok()) {
    SCHECK_LT(
        MonoTime::Now() - start, 5min, IllegalState, Format("Failed to acquire lock $0", path));
    SleepFor(100ms);
  }
  return lock;
}

// Downloads and extracts the old version if it is not in kDownloadDir yet, and returns its bin
// path.
// - The extracted copy is named after the tarball, so a different tarball never reuses it.
// - ready.txt is written last. Once it exists, the copy is used without taking the lock.
// - The tarball and the copy are written to temporary paths and renamed into place, so an
//   interrupted run leaves neither a partial tarball nor a partial copy behind.
Result<std::string> DownloadAndGetBinPath(const BuildInfo& build_info) {
  std::string tar_bin = "tar";
#ifdef __APPLE__
  tar_bin = "gtar";
#endif

  auto env = Env::Default();
  const auto download_url = GetRelevantUrl(build_info);
  const auto tar_file_name = BaseName(download_url);
  SCHECK(
      tar_file_name.ends_with(".tar.gz"), IllegalState,
      Format("Unexpected old version URL: $0", download_url));
  const auto copy_name = tar_file_name.substr(0, tar_file_name.size() - strlen(".tar.gz"));
  const auto copy_path = JoinPathSegments(kDownloadDir, copy_name);
  const auto ready_file = JoinPathSegments(copy_path, "ready.txt");
  const auto bin_path =
      JoinPathSegments(copy_path, Format("yugabyte-$0", build_info.version), "bin");
  if (env->FileExists(ready_file)) {
    LOG(INFO) << bin_path << " already downloaded and ready for use";
    return bin_path;
  }

  RETURN_NOT_OK(CreateSharedDirIfMissing(env, kDownloadDir));
  RETURN_NOT_OK(CreateSharedDirIfMissing(env, kDownloadLocksDir));
  // Several tests, possibly from several build trees, can download the same version at once.
  auto* lock = VERIFY_RESULT(
      LockSharedFile(env, JoinPathSegments(kDownloadLocksDir, "db-upgrade-" + copy_name)));
  auto unlock = ScopeExit([lock, env] { CHECK_OK(env->UnlockFile(lock)); });
  if (env->FileExists(ready_file)) {
    LOG(INFO) << bin_path << " already downloaded and ready for use";
    return bin_path;
  }

  const auto tar_file_path = JoinPathSegments(kDownloadDir, tar_file_name);
  if (!env->FileExists(tar_file_path)) {
    const auto tmp_tar_file_path = Format("$0.tmp.$1", tar_file_path, getpid());
    LOG(INFO) << "Downloading " << download_url << " to " << tar_file_path;
    auto status = RunCommand(
        {"curl", "--fail", "--retry", "3", "--retry-delay", "3", download_url, "-o",
         tmp_tar_file_path});
    if (!status.ok()) {
      WARN_NOT_OK(env->DeleteFile(tmp_tar_file_path), "Failed to delete " + tmp_tar_file_path);
      return status;
    }
    chmod(tmp_tar_file_path.c_str(), 0644);
    RETURN_NOT_OK(env->RenameFile(tmp_tar_file_path, tar_file_path));
  }

  // A copy without ready.txt is left over from an interrupted run.
  if (env->DirExists(copy_path)) {
    const auto stale_path = Format("$0.stale.$1", copy_path, getpid());
    LOG(INFO) << "Moving incomplete " << copy_path << " to " << stale_path;
    RETURN_NOT_OK(env->RenameFile(copy_path, stale_path));
    WARN_NOT_OK(env->DeleteRecursively(stale_path), "Failed to delete " + stale_path);
  }

  std::string tmp_path = copy_path + ".tmp.XXXXXX";
  SCHECK(mkdtemp(tmp_path.data()), IOError, Format("mkdtemp failed for $0", tmp_path));
  auto delete_tmp = ScopeExit([&tmp_path, env] {
    if (env->DirExists(tmp_path)) {
      WARN_NOT_OK(env->DeleteRecursively(tmp_path), "Failed to delete " + tmp_path);
    }
  });
  chmod(tmp_path.c_str(), 0755);
  LOG(INFO) << "Extracting " << tar_file_path << " to " << copy_path;
  RETURN_NOT_OK(RunCommand({tar_bin, "xzf", tar_file_path, "--exclude=._*", "-C", tmp_path}));
  RETURN_NOT_OK(env->RenameFile(tmp_path, copy_path));

  // post_install.sh runs in the final location since it can write absolute paths.
#if defined(__linux__)
  RETURN_NOT_OK(RunCommand({"bash", JoinPathSegments(bin_path, "post_install.sh")}));
#endif

  RETURN_NOT_OK(WriteStringToFileSync(env, MonoTime::Now().ToFormattedString(), ready_file));

  return bin_path;
}

template <typename T>
Status RestartDaemonInVersion(T& daemon, const std::string& bin_path) {
  daemon.Shutdown();
  daemon.SetExe(bin_path);
  return daemon.Restart();
}


// This is a pg19 version which supports upgrade only from certain versions.
// Check if the given version is supported for upgrade.
bool IsUpgradeSupported(const std::string& from_version) {
  auto parts = StringSplit(from_version, '.');
  CHECK_EQ(parts.size(), 4);
  int major = std::stoi(parts[0]);
  auto minor = std::stoi(parts[1]);
  auto patch = std::stoi(parts[2]);
  CHECK_GT(major, 0);
  CHECK_GT(minor, 0);

  // Only versions that accept ysql_yb_major_version_upgrade_compatibility=15 are supported.
  if (major == 2) {
    return minor >= 31;
  }
  if (major == 2025) {
    return std::make_pair(minor, patch) >= std::make_pair(2, 9);
  }
  return std::make_tuple(major, minor, patch) >= std::make_tuple(2026, 1, 4);
}

Status ValidateYsqlMigrationCompatibility(const std::string& old_version_base_path) {
  const auto ysq_migration_sub_dir = JoinPathSegments("share", "ysql_migrations");

  const auto get_ysql_migrations =
      [&ysq_migration_sub_dir](const std::string& base_path) -> Result<std::set<int64_t>> {
    std::vector<std::string> migration_files;
    std::set<int64_t> migration_ghs;
    auto migration_dir = JoinPathSegments(base_path, ysq_migration_sub_dir);
    auto env = Env::Default();
    RETURN_NOT_OK(env->GetChildren(migration_dir, &migration_files));

    for (const auto& file : migration_files) {
      if (!file.ends_with(".sql")) {
        continue;
      }
      // Ex from V59.7__26540__yb_int_pg_stats_v11.sql extract 26540.
      static const boost::regex migration_regex(R"(^V[\d.]+__(\d+)__.*\.sql$)");
      boost::smatch match;
      if (!boost::regex_match(file, match, migration_regex) || match.size() != 2) {
        return STATUS_FORMAT(IllegalState, "Invalid migration file name: $0", file);
      }

      const auto gh_number = VERIFY_RESULT(CheckedStoll(match[1].str()));
      SCHECK(
          migration_ghs.emplace(gh_number).second, IllegalState,
          "Duplicate migration script for GH $0 found: $1", gh_number, file);
    }
    return migration_ghs;
  };

  auto old_version_migrations = VERIFY_RESULT(get_ysql_migrations(old_version_base_path));
  auto current_version_migrations = VERIFY_RESULT(
      get_ysql_migrations(VERIFY_RESULT(env_util::GetRootDirResult(ysq_migration_sub_dir))));

  for (const auto migration : old_version_migrations) {
    SCHECK(
        current_version_migrations.contains(migration), NotFound,
        "Old version migration $0 not found in current version migrations", migration);
  }
  return Status::OK();
}

}  // namespace

const MonoDelta UpgradeTestBase::kNoDelayBetweenNodes = 0s;

UpgradeTestBase::UpgradeTestBase(const std::string& from_version)
    : old_version_info_(CHECK_RESULT(GetBuildInfoForVersion(from_version))) {
  LOG(INFO) << "Old version: " << old_version_info_.version << ": "
            << GetRelevantUrl(old_version_info_);
}

void UpgradeTestBase::SetUp() {
  if (IsSanitizer()) {
    GTEST_SKIP() << "Upgrade testing not supported with sanitizers";
  }

// Disable mac tests in the lab since the lab runs multiple tests in parallel on the mac causing
// these to timeout.
#ifdef __APPLE__
  if (getenv("YB_SPARK_COPY_MODE")) {
    GTEST_SKIP() << "Upgrade testing not supported on mac spark machines";
  }
#endif

  if (GetRelevantUrl(old_version_info_).empty()) {
    GTEST_SKIP() << "Upgrade testing not supported from version " << old_version_info_.version
                 << " for this OS architecture and build type";
  }

  if (GetRelevantUrl(old_version_info_).empty()) {
    GTEST_SKIP() << "Upgrade testing not supported from version " << old_version_info_.version
                 << " for this OS architecture and build type";
  }

  if (!IsUpgradeSupported(old_version_info_.version)) {
    GTEST_SKIP() << "PG19 upgrade not supported from version " << old_version_info_.version;
  }

  ExternalMiniClusterITestBase::SetUp();

  VersionInfo::GetVersionInfoPB(&current_version_info_);
  LOG(INFO) << "Current version: " << current_version_info_.DebugString();
}

Status UpgradeTestBase::StartClusterInOldVersion() {
  ExternalMiniClusterOptions default_opts;
  default_opts.num_masters = 3;
  default_opts.num_tablet_servers = 3;

  return StartClusterInOldVersion(default_opts);
}

// Add the flag_name to undefok list, so that it can be set on all versions even if the version does
// not contain the flag. If the flag_list already contains an undefok flag, append to it, else
// insert a new entry.
void UpgradeTestBase::AddUnDefOkAndSetFlag(
    std::vector<std::string>& flag_list, const std::string& flag_name,
    const std::string& flag_value) {
  AppendCsvFlagValue(flag_list, "undefok", flag_name);
  flag_list.emplace_back(Format("--$0=$1", flag_name, flag_value));
}

void UpgradeTestBase::SetUpOptions(ExternalMiniClusterOptions& opts) {
  opts.enable_ysql = true;
  opts.daemon_bin_path = ASSERT_RESULT(DownloadAndGetBinPath(old_version_info_));

  // There should be at least one tserver running on the same address as master.
  // This will force all masters to run on 127.0.0.2 and tservers to run on 127.0.0.2, 127.0.0.4
  // and 127.0.0.6.
  opts.use_even_ips = true;

  // Disable TEST_always_return_consensus_info_for_succeeded_rpc since it is not upgrade safe.
  AddUnDefOkAndSetFlag(
      opts.extra_master_flags, "TEST_always_return_consensus_info_for_succeeded_rpc", "false");
  AddUnDefOkAndSetFlag(
      opts.extra_tserver_flags, "TEST_always_return_consensus_info_for_succeeded_rpc", "false");

  for (auto* flags : {&opts.extra_master_flags, &opts.extra_tserver_flags}) {
    AddUnDefOkAndSetFlag(*flags, "auto_flags_apply_delay_ms", AsString(kAutoFlagsApplyDelayMs));
  }

  ExternalMiniClusterITestBase::SetUpOptions(opts);
}

uint32 UpgradeTestBase::UpgradeCompatibilityGucValue(MajorUpgradeCompatibilityType type) const {
  return type == MajorUpgradeCompatibilityType::kBackwardsCompatible ? old_ysql_major_version_ : 0;
}

Status UpgradeTestBase::SetMajorUpgradeCompatibilityIfNeeded(MajorUpgradeCompatibilityType type) {
  if (!IsYsqlMajorVersionUpgrade()) {
    return Status::OK();
  }

  auto version = UpgradeCompatibilityGucValue(type);

  LOG(INFO) << "Setting ysql_yb_major_version_upgrade_compatibility to " << version;
  return cluster_->AddAndSetExtraFlag(
      "ysql_yb_major_version_upgrade_compatibility", ToString(version));
}

Status UpgradeTestBase::StartClusterInOldVersion(const ExternalMiniClusterOptions& options) {
  LOG(INFO) << "Starting cluster in version: " << old_version_info_.version;

  RETURN_NOT_OK(ExternalMiniClusterITestBase::StartCluster(options));

  old_version_bin_path_ = cluster_->GetDaemonBinPath();
  old_version_master_bin_path_ = cluster_->GetMasterBinaryPath();
  old_version_tserver_bin_path_ = cluster_->GetTServerBinaryPath();

  RETURN_NOT_OK(cluster_->DeduceBinRoot(&current_version_bin_path_));
  cluster_->SetDaemonBinPath(current_version_bin_path_);
  current_version_master_bin_path_ = cluster_->GetMasterBinaryPath();
  current_version_tserver_bin_path_ = cluster_->GetTServerBinaryPath();
  cluster_->SetDaemonBinPath(old_version_bin_path_);

  RETURN_NOT_OK(ValidateYsqlMigrationCompatibility(DirName(old_version_bin_path_)));

  if (cluster_->opts_.enable_ysql) {
    server::GetStatusRequestPB req;
    server::GetStatusResponsePB resp;
    rpc::RpcController rpc;
    rpc.set_timeout(kRpcTimeout);
    RETURN_NOT_OK(
        cluster_->GetLeaderMasterProxy<server::GenericServiceProxy>().GetStatus(req, &resp, &rpc));
    LOG(INFO) << "From version: " << resp.status().version_info().DebugString();

    old_ysql_major_version_ = resp.status().version_info().ysql_major_version();
    is_ysql_major_version_upgrade_ =
        old_ysql_major_version_ != current_version_info_.ysql_major_version();
  }

  return Status::OK();
}

Status UpgradeTestBase::UpgradeClusterToCurrentVersion(
    MonoDelta delay_between_nodes, bool auto_finalize) {
  LOG(INFO) << "Upgrading cluster to current version";

  RETURN_NOT_OK_PREPEND(
      RestartAllMastersInCurrentVersion(delay_between_nodes), "Failed to restart masters");

  RETURN_NOT_OK_PREPEND(
      PerformYsqlMajorCatalogUpgrade(), "Failed to run ysql major catalog upgrade");

  RETURN_NOT_OK_PREPEND(
      RestartAllTServersInCurrentVersion(delay_between_nodes), "Failed to restart tservers");

  RETURN_NOT_OK(SetMajorUpgradeCompatibilityIfNeeded(MajorUpgradeCompatibilityType::kNone));

  RETURN_NOT_OK_PREPEND(
      PromoteAutoFlags(AutoFlagClass::kLocalVolatile), "Failed to promote volatile AutoFlags");

  if (!auto_finalize) {
    return Status::OK();
  }

  RETURN_NOT_OK_PREPEND(FinalizeUpgrade(), "Failed to finalize upgrade");

  LOG(INFO) << "Cluster upgraded to current version";
  return Status::OK();
}

Status UpgradeTestBase::RestartAllMastersInCurrentVersion(MonoDelta delay_between_nodes) {
  LOG(INFO) << "Restarting all yb-masters in current version";

  RETURN_NOT_OK(
      SetMajorUpgradeCompatibilityIfNeeded(MajorUpgradeCompatibilityType::kBackwardsCompatible));

  for (auto* master : cluster_->master_daemons()) {
    RETURN_NOT_OK(RestartMasterInCurrentVersion(*master, /*wait_for_cluster_to_stabilize=*/false));
    SleepFor(delay_between_nodes);
  }

  RETURN_NOT_OK(WaitForClusterToStabilize());

  return Status::OK();
}

Status UpgradeTestBase::RestartMasterInCurrentVersion(
    ExternalMaster& master, bool wait_for_cluster_to_stabilize) {
  LOG(INFO) << "Restarting yb-master " << master.id() << " in current version";

  if (is_ysql_major_version_upgrade_) {
    // Multiple tests can run on the same box, so use a unique ports.
    master.AddExtraFlag("ysql_upgrade_postgres_port", yb::ToString(cluster_->AllocateFreePort()));
  }

  RETURN_NOT_OK(RestartDaemonInVersion(master, current_version_master_bin_path_));

  if (wait_for_cluster_to_stabilize) {
    RETURN_NOT_OK(WaitForClusterToStabilize());
  }

  return Status::OK();
}

Status UpgradeTestBase::RestartAllTServersInCurrentVersion(MonoDelta delay_between_nodes) {
  LOG(INFO) << "Restarting all yb-tservers in current version";

  for (auto* tserver : cluster_->tserver_daemons()) {
    RETURN_NOT_OK(
        RestartTServerInCurrentVersion(*tserver, /*wait_for_cluster_to_stabilize=*/false));
    SleepFor(delay_between_nodes);
  }

  RETURN_NOT_OK(WaitForClusterToStabilize());

  return Status::OK();
}

Status UpgradeTestBase::RestartTServerInCurrentVersion(
    ExternalTabletServer& ts, bool wait_for_cluster_to_stabilize) {
  LOG(INFO) << "Restarting yb-tserver " << ts.id() << " in current version";
  RETURN_NOT_OK(RestartDaemonInVersion(ts, current_version_tserver_bin_path_));

  if (wait_for_cluster_to_stabilize) {
    RETURN_NOT_OK(WaitForClusterToStabilize());
  }

  return Status::OK();
}

Status UpgradeTestBase::PerformYsqlMajorCatalogUpgrade() {
  if (!is_ysql_major_version_upgrade_) {
    return Status::OK();
  }

  RETURN_NOT_OK(StartYsqlMajorCatalogUpgrade());

  return WaitForYsqlMajorCatalogUpgradeToFinish();
}

Status UpgradeTestBase::StartYsqlMajorCatalogUpgrade() {
  LOG_WITH_FUNC(INFO) << "Starting ysql major upgrade";

  LOG(INFO) << "Running ysql major catalog version upgrade";

  master::StartYsqlMajorCatalogUpgradeRequestPB req;
  master::StartYsqlMajorCatalogUpgradeResponsePB resp;
  rpc::RpcController rpc;
  rpc.set_timeout(kRpcTimeout);
  auto master_admin_proxy = cluster_->GetLeaderMasterProxy<master::MasterAdminProxy>();
  RETURN_NOT_OK(master_admin_proxy.StartYsqlMajorCatalogUpgrade(req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  return Status::OK();
}

Status UpgradeTestBase::WaitForYsqlMajorCatalogUpgradeToFinish() {
  auto master_admin_proxy = cluster_->GetLeaderMasterProxy<master::MasterAdminProxy>();

  auto is_upgrade_done = [&master_admin_proxy]() -> Result<bool> {
    master::IsYsqlMajorCatalogUpgradeDoneRequestPB req;
    master::IsYsqlMajorCatalogUpgradeDoneResponsePB resp;
    rpc::RpcController rpc;
    rpc.set_timeout(kRpcTimeout);
    RETURN_NOT_OK(master_admin_proxy.IsYsqlMajorCatalogUpgradeDone(req, &resp, &rpc));
    if (resp.has_error()) {
      return StatusFromPB(resp.error().status());
    }
    return resp.done();
  };

  return LoggedWaitFor(
      is_upgrade_done, 10min, "Waiting for ysql major catalog upgrade to complete",
      /*initial_delay*/ 1s);
}

Status UpgradeTestBase::PromoteAutoFlags(AutoFlagClass flag_class) {
  LOG(INFO) << "Promoting AutoFlags " << flag_class;

  master::PromoteAutoFlagsRequestPB req;
  master::PromoteAutoFlagsResponsePB resp;
  rpc::RpcController rpc;
  rpc.set_timeout(kRpcTimeout);
  req.set_max_flag_class(ToString(flag_class));
  req.set_promote_non_runtime_flags(false);
  req.set_force(false);
  RETURN_NOT_OK(cluster_->GetLeaderMasterProxy<master::MasterClusterProxy>().PromoteAutoFlags(
      req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  if (resp.flags_promoted()) {
    RETURN_NOT_OK(WaitForAutoFlagsConfigApplied(resp.new_config_version()));
  }

  LOG(INFO) << "Promoted AutoFlags: " << resp.DebugString();

  if (flag_class == AutoFlagClass::kLocalVolatile) {
    // Store the version info in case we want to rollback.
    SCHECK(!auto_flags_rollback_version_, IllegalState, "Already promoted local volatile");
    if (resp.flags_promoted()) {
      auto_flags_rollback_version_ = resp.new_config_version() - 1;
    }
  } else {
    // Can no longer rollback volatile flags.
    auto_flags_rollback_version_.reset();
  }

  return Status::OK();
}

Status UpgradeTestBase::WaitForAutoFlagsConfigApplied(uint32_t config_version) {
  master::GetAutoFlagsConfigRequestPB req;
  master::GetAutoFlagsConfigResponsePB resp;
  rpc::RpcController rpc;
  rpc.set_timeout(kRpcTimeout);
  RETURN_NOT_OK(cluster_->GetLeaderMasterProxy<master::MasterClusterProxy>().GetAutoFlagsConfig(
      req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }
  SCHECK_GE(
      resp.config().config_version(), config_version, IllegalState,
      "Master leader does not have the new AutoFlags config");

  RETURN_NOT_OK(LoggedWaitFor(
      [this, config_version]() -> Result<bool> {
        for (auto* daemon : cluster_->daemons()) {
          if (daemon->IsShutdown()) {
            continue;
          }
          server::GetAutoFlagsConfigVersionRequestPB req;
          server::GetAutoFlagsConfigVersionResponsePB resp;
          rpc::RpcController rpc;
          rpc.set_timeout(kRpcTimeout);
          RETURN_NOT_OK(cluster_->GetProxy<server::GenericServiceProxy>(daemon)
                            .GetAutoFlagsConfigVersion(req, &resp, &rpc));
          if (resp.config_version() < config_version) {
            return false;
          }
        }
        return true;
      },
      60s * kTimeMultiplier, Format("Waiting for all daemons to get AutoFlags config $0",
                                    config_version),
      /*initial_delay=*/100ms));

  // A daemon that gets the config before its apply time applies it at that time, so wait for it.
  if (resp.config().has_config_apply_time()) {
    HybridTime apply_time;
    RETURN_NOT_OK(apply_time.FromUint64(resp.config().config_apply_time()));
    const auto time_left = MonoDelta::FromMicroseconds(
        static_cast<int64_t>(apply_time.GetPhysicalValueMicros()) - GetCurrentTimeMicros());
    if (time_left > -500ms) {
      SleepFor(time_left + 500ms);
    }
  }

  return Status::OK();
}

Status UpgradeTestBase::FinalizeYsqlMajorCatalogUpgrade() {
  if (!is_ysql_major_version_upgrade_) {
    return Status::OK();
  }

  LOG(INFO) << "Finalizing ysql major catalog upgrade";

  master::FinalizeYsqlMajorCatalogUpgradeRequestPB req;
  master::FinalizeYsqlMajorCatalogUpgradeResponsePB resp;
  rpc::RpcController rpc;
  rpc.set_timeout(kRpcTimeout);
  RETURN_NOT_OK(
      cluster_->GetLeaderMasterProxy<master::MasterAdminProxy>().FinalizeYsqlMajorCatalogUpgrade(
          req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  return Status::OK();
}

Status UpgradeTestBase::PerformYsqlUpgrade() {
  if (!cluster_->opts_.enable_ysql) {
    return Status::OK();
  }

  LOG(INFO) << "Running ysql upgrade";

  tserver::UpgradeYsqlRequestPB req;
  tserver::UpgradeYsqlResponsePB resp;
  rpc::RpcController rpc;
  rpc.set_timeout(4min * kTimeMultiplier);

  RETURN_NOT_OK(cluster_->GetTServerProxy<tserver::TabletServerAdminServiceProxy>(0).UpgradeYsql(
      req, &resp, &rpc));

  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  return Status::OK();
}

Status UpgradeTestBase::FinalizeUpgrade() {
  LOG(INFO) << "Finalizing upgrade";

  RETURN_NOT_OK(SetMajorUpgradeCompatibilityIfNeeded(MajorUpgradeCompatibilityType::kNone));

  RETURN_NOT_OK_PREPEND(
      FinalizeYsqlMajorCatalogUpgrade(), "Failed to run ysql major catalog upgrade");

  RETURN_NOT_OK_PREPEND(PromoteAutoFlags(), "Failed to promote AutoFlags");

  // The promoted AutoFlags start the LISTEN/NOTIFY bootstrap. Its catalog version bumps make a
  // concurrent CREATE DATABASE in the test fail with a serialization error.
  // On an upgraded universe the bootstrap also runs CREATE DATABASE yb_system, overlapping the
  // previous major catalog cleanup, so it needs more than the default timeout.
  if (cluster_->opts_.enable_ysql && wait_for_listen_notify_bootstrap_) {
    RETURN_NOT_OK(pgwrapper::WaitForListenNotifyBootstrap(
        [this] { return cluster_->ConnectToDB(master::kYbSystemDbName); },
        MonoDelta::FromSeconds(180 * kTimeMultiplier)));
  }

  RETURN_NOT_OK_PREPEND(PerformYsqlUpgrade(), "Failed to perform ysql upgrade");

  // Set the current version bin path for the cluster, so that any newly added nodes get started on
  // the new version.
  cluster_->SetDaemonBinPath(current_version_bin_path_);

  return Status::OK();
}

Status UpgradeTestBase::RollbackYsqlMajorCatalogVersion() {
  if (!is_ysql_major_version_upgrade_) {
    return Status::OK();
  }

  LOG(INFO) << "Running ysql major catalog rollback";

  master::RollbackYsqlMajorCatalogVersionRequestPB req;
  master::RollbackYsqlMajorCatalogVersionResponsePB resp;
  rpc::RpcController rpc;
  // Rollback RPC is synchronous and can take a while.
  rpc.set_timeout(3min);
  RETURN_NOT_OK(
      cluster_->GetLeaderMasterProxy<master::MasterAdminProxy>().RollbackYsqlMajorCatalogVersion(
          req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  return Status::OK();
}

Status UpgradeTestBase::RollbackVolatileAutoFlags() {
  if (!auto_flags_rollback_version_) {
    return Status::OK();
  }

  LOG(INFO) << "Rolling back AutoFlags to version " << *auto_flags_rollback_version_;

  master::RollbackAutoFlagsRequestPB req;
  master::RollbackAutoFlagsResponsePB resp;
  rpc::RpcController rpc;
  rpc.set_timeout(kRpcTimeout);
  req.set_rollback_version(*auto_flags_rollback_version_);
  RETURN_NOT_OK(cluster_->GetLeaderMasterProxy<master::MasterClusterProxy>().RollbackAutoFlags(
      req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }
  auto_flags_rollback_version_.reset();

  if (resp.flags_rolledback()) {
    RETURN_NOT_OK(WaitForAutoFlagsConfigApplied(resp.new_config_version()));
  }

  LOG(INFO) << "Rolled back AutoFlags: " << resp.DebugString();

  return Status::OK();
}

Status UpgradeTestBase::RollbackClusterToOldVersion(MonoDelta delay_between_nodes) {
  LOG(INFO) << "Rolling back upgrade";

  RETURN_NOT_OK(
      SetMajorUpgradeCompatibilityIfNeeded(MajorUpgradeCompatibilityType::kBackwardsCompatible));

  RETURN_NOT_OK_PREPEND(RollbackVolatileAutoFlags(), "Failed to rollback Volatile AutoFlags");

  RETURN_NOT_OK_PREPEND(
      RestartAllTServersInOldVersion(delay_between_nodes), "Failed to restart tservers");

  RETURN_NOT_OK_PREPEND(
      RollbackYsqlMajorCatalogVersion(), "Failed to run ysql major catalog rollback");

  RETURN_NOT_OK_PREPEND(
      RestartAllMastersInOldVersion(delay_between_nodes), "Failed to restart masters");

  RETURN_NOT_OK(SetMajorUpgradeCompatibilityIfNeeded(MajorUpgradeCompatibilityType::kNone));

  LOG(INFO) << "Cluster rolled back to old version";
  return Status::OK();
}

Status UpgradeTestBase::RestartAllMastersInOldVersion(MonoDelta delay_between_nodes) {
  LOG(INFO) << "Restarting all yb-masters in old version";

  for (auto* master : cluster_->master_daemons()) {
    RETURN_NOT_OK(RestartMasterInOldVersion(*master, /*wait_for_cluster_to_stabilize=*/false));
    SleepFor(delay_between_nodes);
  }

  RETURN_NOT_OK(WaitForClusterToStabilize());

  return Status::OK();
}

Status UpgradeTestBase::RestartMasterInOldVersion(
    ExternalMaster& master, bool wait_for_cluster_to_stabilize) {
  LOG(INFO) << "Restarting yb-master " << master.id() << " in old version";

  if (is_ysql_major_version_upgrade_) {
    // Multiple tests can run on the same box, so use a unique ports.
    master.RemoveExtraFlag("ysql_upgrade_postgres_port");
  }

  RETURN_NOT_OK(RestartDaemonInVersion(master, old_version_master_bin_path_));

  if (wait_for_cluster_to_stabilize) {
    RETURN_NOT_OK(WaitForClusterToStabilize());
  }

  return Status::OK();
}

Status UpgradeTestBase::RestartAllTServersInOldVersion(MonoDelta delay_between_nodes) {
  LOG(INFO) << "Restarting all yb-tservers in old version";

  for (auto* tserver : cluster_->tserver_daemons()) {
    RETURN_NOT_OK(RestartTServerInOldVersion(*tserver, /*wait_for_cluster_to_stabilize=*/false));
    SleepFor(delay_between_nodes);
  }

  RETURN_NOT_OK(WaitForClusterToStabilize());

  return Status::OK();
}

Status UpgradeTestBase::RestartTServerInOldVersion(
    ExternalTabletServer& ts, bool wait_for_cluster_to_stabilize) {
  LOG(INFO) << "Restarting yb-tserver " << ts.id() << " in old version";

  RETURN_NOT_OK(RestartDaemonInVersion(ts, old_version_tserver_bin_path_));

  if (wait_for_cluster_to_stabilize) {
    RETURN_NOT_OK(WaitForClusterToStabilize());
  }

  return Status::OK();
}

Status UpgradeTestBase::WaitForClusterToStabilize() {
  RETURN_NOT_OK(cluster_->WaitForTabletServerCount(cluster_->num_tablet_servers(), 5min));

  return Status::OK();
}

}  // namespace yb
