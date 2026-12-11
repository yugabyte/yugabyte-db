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

#pragma once

#include "yb/integration-tests/external_mini_cluster-itest-base.h"
#include "yb/util/test_thread_holder.h"
#include "yb/common/version_info.pb.h"

namespace yb {

struct BuildInfo {
  std::string version;
  std::string build_number;
  std::string linux_release_x86_url;
  // Optional. Used by fastdebug builds of the current version when set.
  std::string linux_fastdebug_x86_url;
  std::string linux_release_aarch64_url;
  std::string darwin_release_arm64_url;
};

struct ReleaseBuild {
  std::string version;       // 2025.2.9.1
  std::string build_number;  // b3
};

// The published releases of `series` (for example 2025.2) in `git ls-remote --tags` output, newest
// first. Release engineering tags a published release vYYYY.N.M.P on the same commit as the
// YYYY.N.M.P-b<N> tag of the build that shipped. A build that never shipped has only its build tag.
// Fails if the output has no build tag of `series`: a series has build tags long before its first
// release, so the output is not a usable tag list.
Result<std::vector<ReleaseBuild>> ParseReleases(
    const std::string& series, const std::string& ls_remote);

YB_DEFINE_ENUM(MajorUpgradeCompatibilityType, (kNone)(kBackwardsCompatible));

// Helper class to perform upgrades and rollback of Yugabyte DB.
// This test sets up a ExternalMini cluster on an older yb version and helps upgrade it to the
// current version, and rollback to the older version.
class UpgradeTestBase : public ExternalMiniClusterITestBase {
 public:
  explicit UpgradeTestBase(const std::string& from_version);
  virtual ~UpgradeTestBase() = default;

  void SetUp() override;

 protected:
  static const MonoDelta kNoDelayBetweenNodes;
  void SetUpOptions(ExternalMiniClusterOptions& opts) override;

  void AddUnDefOkAndSetFlag(
      std::vector<std::string>& flag_list, const std::string& flag_name,
      const std::string& flag_value);

  Status SetMajorUpgradeCompatibilityIfNeeded(MajorUpgradeCompatibilityType type);

  Status StartClusterInOldVersion();
  Status StartClusterInOldVersion(const ExternalMiniClusterOptions& options);

  Status UpgradeClusterToCurrentVersion(
      MonoDelta delay_between_nodes = 3s, bool auto_finalize = true);

  Status RestartAllMastersInCurrentVersion(MonoDelta delay_between_nodes = 3s);
  Status RestartMasterInCurrentVersion(
      ExternalMaster& master, bool wait_for_cluster_to_stabilize = true);
  Status RestartAllTServersInCurrentVersion(MonoDelta delay_between_nodes = 3s);
  Status RestartTServerInCurrentVersion(
      ExternalTabletServer& ts, bool wait_for_cluster_to_stabilize = true);

  virtual Status PerformYsqlMajorCatalogUpgrade();

  // Only starts the upgrade. WaitForYsqlMajorCatalogUpgradeToFinish should be called to wait for
  // the upgrade to finish.
  Status StartYsqlMajorCatalogUpgrade();
  Status WaitForYsqlMajorCatalogUpgradeToFinish();

  virtual Status FinalizeUpgrade();

  Status PromoteAutoFlags(AutoFlagClass flag_class = AutoFlagClass::kExternal);

  // Waits until every running yb-master and yb-tserver has applied this AutoFlags config version.
  Status WaitForAutoFlagsConfigApplied(uint32_t config_version);

  virtual Status FinalizeYsqlMajorCatalogUpgrade();

  Status PerformYsqlUpgrade();

  Status RollbackClusterToOldVersion(MonoDelta delay_between_nodes = 3s);

  Status RestartAllMastersInOldVersion(MonoDelta delay_between_nodes = 3s);
  Status RestartMasterInOldVersion(
      ExternalMaster& master, bool wait_for_cluster_to_stabilize = true);

  Status RestartAllTServersInOldVersion(MonoDelta delay_between_nodes = 3s);
  Status RestartTServerInOldVersion(
      ExternalTabletServer& ts, bool wait_for_cluster_to_stabilize = true);

  virtual Status RollbackYsqlMajorCatalogVersion();

  Status RollbackVolatileAutoFlags();

  // Wait for the cluster to stabilize after an upgrade or rollback.
  // Waits for all tservers to register with the master leader, which happens after all tablets
  // have been bootstrapped.
  Status WaitForClusterToStabilize();

  BuildInfo old_version_info() const { return old_version_info_; }
  // Can only be used after the cluster has been started in the old version.
  const std::string& old_version_bin_path() const { return old_version_bin_path_; }
  const std::string& current_version_bin_path() const { return current_version_bin_path_; }
  // Can only be used after SetUp has been called.
  VersionInfoPB current_version_info() const { return current_version_info_; }
  TestThreadHolder test_thread_holder_;

  uint32 UpgradeCompatibilityGucValue(MajorUpgradeCompatibilityType type) const;
  bool IsYsqlMajorVersionUpgrade() const { return is_ysql_major_version_upgrade_; }

  // Tests that cannot connect to YSQL after the upgrade set this to false.
  bool wait_for_listen_notify_bootstrap_ = true;

 private:
  const std::string from_version_;
  // Set by SetUp.
  BuildInfo old_version_info_;
  VersionInfoPB current_version_info_;

  std::string old_version_bin_path_, current_version_bin_path_;
  std::string old_version_master_bin_path_, current_version_master_bin_path_;
  std::string old_version_tserver_bin_path_, current_version_tserver_bin_path_;

  std::optional<uint32> auto_flags_rollback_version_;

  uint32 old_ysql_major_version_ = 0;
  bool is_ysql_major_version_upgrade_ = false;
};

// From build versions.
static constexpr auto kBuild_2024_2_4_0 = "2024.2.4.0";
static constexpr auto kBuild_2_25_0_0 = "2.25.0.0";
static constexpr auto kBuild_2025_1_1_0 = "2025.1.1.0";
static constexpr auto kBuild_2025_2_9_0 = "2025.2.9.0";
static constexpr auto kBuild_2026_1_2_0 = "2026.1.2.0";
static constexpr auto kBuild_2026_1_4_0 = "2026.1.4.0";
static constexpr auto kBuild_2_31_0_1900 = "2.31.0.1900";

// The newest published release of a series that this build can upgrade from, looked up from the
// GitHub release tags (cached per machine for 4 hours) and downloaded from downloads.yugabyte.com.
// While the series has no such release, tests from it are skipped. A test that needs its source to
// lack a feature must use a fixed kBuild_* version instead: a later release can add it.
static constexpr auto kBuild_Latest_2025_2 = "latest:2025.2";
static constexpr auto kBuild_Latest_2026_1 = "latest:2026.1";
static constexpr auto kBuild_Latest_2026_2 = "latest:2026.2";

}  // namespace yb
