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

#include <future>
#include <memory>
#include <vector>

#include "yb/client/client_fwd.h"

#include "yb/consensus/log_fwd.h"

#include "yb/docdb/local_waiting_txn_registry.h"

#include "yb/hnsw/hnsw_fwd.h"

#include "yb/rocksdb/rocksdb_fwd.h"
#include "yb/rocksdb/env.h"

#include "yb/server/server_fwd.h"

#include "yb/tablet/tablet_fwd.h"
#include "yb/tablet/tablet_retention_policy.h"

#include "yb/util/env.h"
#include "yb/util/metrics.h"
#include "yb/util/threadpool.h"

namespace rocksdb {
class Cache;
class EventListener;
class MemoryMonitor;
class Env;

struct RocksDBPriorityThreadPoolMetrics;
}

namespace yb {

class AutoFlagsManagerBase;
class Cgroup;
class Env;
class MemTracker;
class MetricRegistry;

namespace tablet {

struct TabletFullCompactionListener;

// Common for all tablets within TabletManager.
struct TabletOptions {
  std::shared_ptr<rocksdb::Cache> block_cache;
  std::shared_ptr<rocksdb::MemoryMonitor> memory_monitor;
  std::vector<std::shared_ptr<rocksdb::EventListener>> listeners;
  yb::Env* env = Env::Default();
  rocksdb::Env* rocksdb_env = rocksdb::Env::Default();
  std::shared_ptr<rocksdb::RateLimiter> rate_limiter;
  std::shared_ptr<rocksdb::RocksDBPriorityThreadPoolMetrics> priority_thread_pool_metrics;
};

struct MutableTabletOptions {
  rocksdb::AllowCompactionFailures allow_compaction_failures =
      rocksdb::AllowCompactionFailures::kFalse;
};

using TransactionManagerProvider = std::function<client::TransactionManager&()>;

YB_DEFINE_ENUM(VectorIndexThreadPoolType, (kBackground)(kBackfill)(kInsert));

using VectorIndexThreadPoolProvider = std::function<rpc::ThreadPool*(VectorIndexThreadPoolType)>;
using VectorIndexCompactionTokenProvider = std::function<PriorityThreadPoolTokenPtr()>;

struct TabletInitData {
  RaftGroupMetadataPtr metadata;
  std::shared_future<client::YBClient*> client_future;
  scoped_refptr<server::Clock> clock;
  std::shared_ptr<MemTracker> parent_mem_tracker;
  std::shared_ptr<MemTracker> parent_block_based_table_mem_tracker;
  std::shared_ptr<MemTracker> parent_block_based_table_builder_mem_tracker;
  std::shared_ptr<MemTracker> read_wal_mem_tracker;
  MetricRegistry* metric_registry = nullptr;
  log::LogAnchorRegistryPtr log_anchor_registry;
  TabletOptions tablet_options;
  MutableTabletOptions mutable_tablet_options;
  std::string log_prefix_suffix;
  TabletContext* tablet_context = nullptr;
  TransactionParticipantContext* transaction_participant_context = nullptr;
  client::LocalTabletFilter local_tablet_filter;
  TransactionCoordinatorContext* transaction_coordinator_context = nullptr;
  TransactionsEnabled txns_enabled = TransactionsEnabled::kTrue;
  IsSysCatalogTablet is_sys_catalog = IsSysCatalogTablet::kFalse;
  // A tserver's private copy of the master system catalog tablet. It has a transaction participant
  // that never asks a coordinator for a transaction's status, it ignores AutoFlags config ops, and
  // it never enters quiescent mode.
  bool local_catalog_copy = false;
  SnapshotCoordinator* snapshot_coordinator = nullptr;
  TabletSplitter* tablet_splitter = nullptr;
  AllowedHistoryCutoffProvider allowed_history_cutoff_provider;
  IsTransactionalXClusterTargetProvider is_transactional_xcluster_target_provider = nullptr;
  TransactionManagerProvider transaction_manager_provider;
  docdb::LocalWaitingTxnRegistry* waiting_txn_registry = nullptr;
  ThreadPool* wait_queue_pool = nullptr;
  // Per-DB cgroup for wait-queue tasks. Set at construction time when QoS is active and the
  // tablet belongs to a user database; null otherwise.
  Cgroup* wait_queue_cgroup = nullptr;
  AutoFlagsManagerBase* auto_flags_manager = nullptr;
  ThreadPool* full_compaction_pool;
  ThreadPool* admin_triggered_compaction_pool;
  // Backs the tablet's serial token for intent SST file cleanup and for the regular DB flushes
  // requested by the intents DB flush filter. Required when the tablet has a transaction
  // participant.
  ThreadPool* intent_cleanup_pool = nullptr;
  scoped_refptr<yb::AtomicGauge<uint64_t>> post_split_compaction_added;
  std::shared_ptr<TierMigrationHooks> tier_migration_hooks;
  client::YBMetaDataCache* metadata_cache;
  std::function<SchemaVersion(const TableId&, const ColocationId&)>
      get_min_xcluster_schema_version = nullptr;
  rpc::Messenger* messenger = nullptr;
  VectorIndexThreadPoolProvider vector_index_thread_pool_provider = {};
  VectorIndexCompactionTokenProvider vector_index_compaction_token_provider = {};
  hnsw::BlockCachePtr vector_index_block_cache = {};
  std::function<void(const RaftGroupMetadata&)> schedule_tablet_metadata_validation = nullptr;
};

} // namespace tablet
} // namespace yb
