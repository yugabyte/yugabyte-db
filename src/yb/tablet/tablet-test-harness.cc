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

#include "yb/tablet/tablet-test-harness.h"

#include "yb/consensus/log_anchor_registry.h"

#include "yb/dockv/partition.h"

#include "yb/qlexpr/index.h"

#include "yb/server/logical_clock.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_context.h"
#include "yb/tablet/tablet_metadata.h"

#include "yb/util/result.h"

using std::vector;

namespace yb::tablet {

std::pair<dockv::PartitionSchema, dockv::Partition> CreateDefaultPartition(const Schema& schema) {
  // Create a default partition schema.
  dockv::PartitionSchema partition_schema;
  CHECK_OK(dockv::PartitionSchema::FromPB(PartitionSchemaPB(), schema, &partition_schema));

  // Create the tablet partitions.
  vector<dockv::Partition> partitions;
  CHECK_OK(partition_schema.CreatePartitions({}, schema, &partitions));
  CHECK_EQ(1, partitions.size());
  return std::make_pair(partition_schema, partitions[0]);
}

TabletTestHarness::TabletTestHarness(const Schema& schema, Options options)
    : options_(std::move(options)), schema_(schema) {}

TabletTestHarness::~TabletTestHarness() = default;

Status TabletTestHarness::Create(bool first_time) {
  std::pair<dockv::PartitionSchema, dockv::Partition> partition(CreateDefaultPartition(schema_));

  // Build the Tablet
  if (options_.extra_data_dirs.empty()) {
    fs_manager_.reset(new FsManager(options_.env, options_.root_dir, "tserver_test"));
  } else {
    FsManagerOpts fs_opts;
    fs_opts.wal_paths = {options_.root_dir};
    fs_opts.data_paths = {options_.root_dir};
    for (const auto& [dir, tier] : options_.extra_data_dirs) {
      fs_opts.data_paths.push_back(dir);
      fs_opts.tier_by_path[dir] = tier;
    }
    fs_opts.server_type = "tserver_test";
    fs_manager_.reset(new FsManager(options_.env, fs_opts));
  }
  if (first_time) {
    RETURN_NOT_OK(fs_manager_->CreateInitialFileSystemLayout());
  }
  RETURN_NOT_OK(fs_manager_->CheckAndOpenFileSystemRoots());

  auto table_info = TableInfo::TEST_Create(
      "YBTableTest", "test", "YBTableTest", options_.table_type, schema_, partition.first);
  auto metadata = VERIFY_RESULT(RaftGroupMetadata::TEST_LoadOrCreate(RaftGroupMetadataData {
    .fs_manager = fs_manager_.get(),
    .table_info = table_info,
    .raft_group_id = options_.tablet_id,
    .partition = partition.second,
    .tablet_data_state = TABLET_DATA_READY,
    .snapshot_schedules = {},
    .hosted_services = {},
  }));
  if (options_.enable_metrics) {
    metrics_registry_.reset(new MetricRegistry());
  }

  clock_ = server::LogicalClock::CreateStartingAt(HybridTime::kInitial);
  tablet_.reset(new Tablet(MakeTabletInitData(metadata)));
  return Status::OK();
}

Status TabletTestHarness::Open() {
  RETURN_NOT_OK(tablet_->Open());
  tablet_->MarkFinishedBootstrapping();
  return tablet_->EnableCompactions(/* blocking_rocksdb_shutdown_start_ops_pause = */ nullptr);
}

Result<TabletPtr> TabletTestHarness::OpenTablet(const TabletId& tablet_id) {
  auto metadata = VERIFY_RESULT(RaftGroupMetadata::Load(fs_manager_.get(), tablet_id));
  std::shared_ptr<Tablet> tablet(new Tablet(MakeTabletInitData(metadata)));
  RETURN_NOT_OK(tablet->Open());
  tablet->MarkFinishedBootstrapping();
  RETURN_NOT_OK(
      tablet->EnableCompactions(/* blocking_rocksdb_shutdown_start_ops_pause = */ nullptr));
  return tablet;
}

TabletInitData TabletTestHarness::MakeTabletInitData(const RaftGroupMetadataPtr& metadata) {
  return TabletInitData {
      .metadata = metadata,
      .client_future = std::shared_future<client::YBClient*>(),
      .clock = clock_,
      .parent_mem_tracker = std::shared_ptr<MemTracker>(),
      .parent_block_based_table_mem_tracker = std::shared_ptr<MemTracker>(),
      .parent_block_based_table_builder_mem_tracker = std::shared_ptr<MemTracker>(),
      .read_wal_mem_tracker = std::shared_ptr<MemTracker>(),
      .metric_registry = metrics_registry_.get(),
      .log_anchor_registry = new log::LogAnchorRegistry(),
      .tablet_options = TabletOptions(),
      .mutable_tablet_options = MutableTabletOptions{},
      .log_prefix_suffix = std::string(),
      .tablet_context = &StandaloneTabletContext::Instance(),
      .transaction_participant_context = nullptr,
      .local_tablet_filter = client::LocalTabletFilter(),
      .transaction_coordinator_context = nullptr,
      .txns_enabled = TransactionsEnabled::kFalse,
      .is_sys_catalog = IsSysCatalogTablet::kFalse,
      .snapshot_coordinator = nullptr,
      .tablet_splitter = nullptr,
      .allowed_history_cutoff_provider = {},
      .transaction_manager_provider = nullptr,
      .full_compaction_pool = nullptr,
      .admin_triggered_compaction_pool = nullptr,
      .post_split_compaction_added = nullptr,
      .tier_migration_hooks = nullptr,
      .metadata_cache = nullptr,
    };
}

} // namespace yb::tablet
