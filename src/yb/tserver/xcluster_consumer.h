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

#include <condition_variable>
#include <map>
#include <unordered_map>
#include <unordered_set>

#include "yb/common/common_types.pb.h"
#include "yb/common/constants.h"

#include <boost/functional/hash.hpp>
#include <boost/multi_index/hashed_index.hpp>
#include <boost/multi_index/mem_fun.hpp>
#include <boost/multi_index/member.hpp>
#include <boost/multi_index_container.hpp>

#include "yb/cdc/cdc_consumer.pb.h"
#include "yb/cdc/cdc_types.h"
#include "yb/cdc/xcluster_types.h"
#include "yb/client/client_fwd.h"

#include "yb/tserver/xcluster_consumer_if.h"
#include "yb/tserver/xcluster_consumer_replication_error.h"
#include "yb/tserver/xcluster_poller_stats.h"

#include "yb/gutil/ref_counted.h"
#include "yb/util/flags/flags_callback.h"
#include "yb/util/locks.h"
#include "yb/util/metrics.h"
#include "yb/util/monotime.h"

namespace rocksdb {
class RateLimiter;
}  // namespace rocksdb

namespace yb {
class HostPort;
class Thread;
class ThreadPool;
class XClusterTest_LeaderFailoverTest_Test;

namespace rpc {
class Messenger;
class Rpcs;
}  // namespace rpc

namespace cdc {
class CDCStateTable;
class GetChangesCdcTableOptionsPB;
}  // namespace cdc

namespace client {
class XClusterRemoteClientHolder;
}  // namespace client

namespace tserver {
class AutoFlagsVersionHandler;
class XClusterPoller;
class TabletServer;
class TserverXClusterContextIf;

class XClusterConsumer : public XClusterConsumerIf {
 public:
  XClusterConsumer(
      std::function<int64_t(const TabletId&)> get_leader_term, const std::string& ts_uuid,
      client::YBClient& local_client, ConnectToPostgresFunc connect_to_pg_func,
      GetNamespaceInfoFunc get_namespace_info_func,
      TserverXClusterContextIf& xcluster_context,
      const scoped_refptr<MetricEntity>& server_metric_entity);

  ~XClusterConsumer();
  Status Init();
  void Shutdown() override EXCLUDES(shutdown_mutex_);

  // Refreshes the in memory state when we receive a new registry from master.
  void HandleMasterHeartbeatResponse(
      const cdc::ConsumerRegistryPB* consumer_registry, int32_t cluster_config_version) override;

  std::vector<TabletId> TEST_producer_tablets_running() const override;

  std::vector<std::shared_ptr<XClusterPoller>> TEST_ListPollers() const override;

  std::vector<XClusterPollerStats> GetPollerStats() const override;

  CdcTableStats GetCdcTableStats() const override
      EXCLUDES(master_data_mutex_, pollers_map_mutex_, cdc_table_polling_mutex_);

  std::string LogPrefix();

  // Return the value stored in cluster_config_version_. Since we are reading an atomic variable,
  // we don't need to hold the mutex.
  int32_t cluster_config_version() const override NO_THREAD_SAFETY_ANALYSIS;

  void HandleCdcTableRegistry(const cdc::CdcTablePollerRegistryPB& registry) override
      EXCLUDES(master_data_mutex_);

  uint64_t cdc_table_registry_version() const override {
    return cdc_table_registry_version_.load(std::memory_order_acquire);
  }

  void HandleCdcTableCatalogSafeTimes(const cdc::CdcTableCatalogSafeTimesPB& safe_times) override
      EXCLUDES(master_data_mutex_, cdc_table_polling_mutex_);

  // What a CDC table poller of a tablet other than the sys catalog tablet puts in its request:
  // the replica identities of the polled tables that the tablet holds, and the commit time that
  // they are known up to. Both from the same registry, so that no change is asked for with a
  // replica identity from before a change to it.
  void FillCdcTableGetChangesOptions(
      const xrepl::StreamId& stream_id, const TabletId& tablet_id,
      cdc::GetChangesCdcTableOptionsPB* options) const EXCLUDES(cdc_table_polling_mutex_);

  void FillCdcTableSplitReports(
      google::protobuf::RepeatedPtrField<cdc::CdcTableSplitReportPB>* reports) override
      EXCLUDES(pollers_map_mutex_);

  void FillCdcTableSafeTimeReport(cdc::CdcTableSafeTimeReportPB* report) override
      EXCLUDES(pollers_map_mutex_, cdc_table_safe_time_report_mutex_);

  void HandleCdcTableSafeTimeAck(std::optional<uint64_t> acked_cover_seqno) override
      EXCLUDES(cdc_table_safe_time_report_mutex_);

  void TEST_IncrementNumSuccessfulWriteRpcs() { TEST_num_successful_write_rpcs_++; }

  uint32_t TEST_GetNumSuccessfulWriteRpcs() override {
    return TEST_num_successful_write_rpcs_.load(std::memory_order_acquire);
  }

  void WriteServerMetaCacheAsJson(JsonWriter& writer) const override;

  Status ReloadCertificates() override;

  // Get notified after the safe time table is updated.
  void AddSafeTimePublishCallback(std::function<void()> callback)
      EXCLUDES(safe_time_callback_mutex_);

  SchemaVersion GetMinXClusterSchemaVersion(
      const TableId& table_id, const ColocationId& colocation_id) override;

  void PopulateMasterHeartbeatRequest(
      master::TSHeartbeatRequestPB* req, bool needs_full_tablet_report) override;

  void StoreReplicationError(
      const XClusterPollerId& poller_id, ReplicationErrorPb error,
      const std::string& error_detail);

  Status ReportNewAutoFlagConfigVersion(
      const xcluster::ReplicationGroupId& replication_group_id, uint32_t new_version) const;

  void ClearAllClientMetaCaches() const override;

  void IncrementApplyFailureCount() { metric_apply_failure_count_->Increment(); }

  void IncrementPollFailureCount() { metric_poll_failure_count_->Increment(); }

  scoped_refptr<Counter> TEST_metric_replication_error_count() const override {
    return metric_replication_error_count_;
  }

  scoped_refptr<Counter> TEST_metric_apply_failure_count() const override {
    return metric_apply_failure_count_;
  }

  scoped_refptr<Counter> TEST_metric_poll_failure_count() const override {
    return metric_poll_failure_count_;
  }

  // The CDC table pollers count here, not in the xCluster counters above.
  struct CdcTablePollerMetrics {
    scoped_refptr<Counter> apply_failures;
    scoped_refptr<Counter> poll_failures;
    scoped_refptr<Counter> local_get_changes;
    scoped_refptr<Counter> skipped_applies;
  };

  const CdcTablePollerMetrics& cdc_table_poller_metrics() const {
    return cdc_table_poller_metrics_;
  }
 private:
  FRIEND_TEST(yb::XClusterTest, LeaderFailoverTest);

  // Runs a thread that periodically polls for any new threads.
  void RunThread() EXCLUDES(shutdown_mutex_);

  // Loops through all the entries in the registry and creates a producer -> consumer tablet
  // mapping.
  void UpdateReplicationGroupInMemState(
      const xcluster::ReplicationGroupId& replication_group_id,
      const yb::cdc::ProducerEntryPB& producer_entry_pb) REQUIRES(master_data_mutex_);

  void ProcessStreamSchemaVersions(
      const xrepl::StreamId& stream_id, const TableId& consumer_table_id,
      const cdc::SchemaVersionsPB& schema_versions,
      std::unordered_map<SchemaVersion, SchemaVersion>& schema_version_map,
      const ColocationId& colocation_id = kColocationIdNotSet) REQUIRES(master_data_mutex_);

  // Loops through all entries in registry from master to check if all producer tablets are being
  // polled for.
  void TriggerPollForNewTablets() EXCLUDES (master_data_mutex_);

  Result<std::shared_ptr<client::XClusterRemoteClientHolder>> CreateSourceClient(
      const xcluster::ReplicationGroupId& replication_group_id) REQUIRES_SHARED(master_data_mutex_);

  // Loop through pollers and check if they should still be polling, if not, shut them down.
  void TriggerDeletionOfOldPollers() EXCLUDES (master_data_mutex_);

  bool ShouldContinuePolling(
      const xcluster::ProducerTabletInfo producer_tablet_info, XClusterPoller& poller,
      std::string& reason) REQUIRES_SHARED(master_data_mutex_);

  void UpdatePollerSchemaVersionMaps(
      std::shared_ptr<XClusterPoller> xcluster_poller, const xrepl::StreamId& stream_id) const
      REQUIRES_SHARED(master_data_mutex_);

  void RemoveFromPollersMap(const xcluster::ProducerTabletInfo producer_tablet_info);

  // Adds the tablets of cdc_table_registry_ that this tserver may poll to
  // producer_consumer_tablet_map_from_master_.
  void AddCdcTableTablets() REQUIRES(master_data_mutex_);

  void StartCdcTablePoller(const xcluster::XClusterTabletInfo& tablet_info, int64_t leader_term)
      REQUIRES_SHARED(master_data_mutex_) REQUIRES(pollers_map_mutex_);

  // Creates the thread pool and rate limiter of the CDC table pollers, once.
  Status InitCdcTablePolling() REQUIRES(master_data_mutex_);

  void SetCdcTableRateLimiterSpeed();

  void SetRateLimiterSpeed();

  void PublishXClusterSafeTime();

  Status PublishXClusterSafeTimeInternal();

  // Mutex and cond for should_run_ state.
  std::mutex shutdown_mutex_;
  std::condition_variable run_thread_cond_;
  std::atomic_bool is_shutdown_ = false;

  // Mutex for producer_consumer_tablet_map_from_master_.
  mutable rw_spinlock master_data_mutex_;

  // Mutex for producer_pollers_map_.
  mutable rw_spinlock pollers_map_mutex_ ACQUIRED_AFTER(master_data_mutex_);

  std::function<int64_t(const TabletId&)> get_leader_term_func_;

  class TabletTag;
  using ProducerConsumerTabletMap = boost::multi_index_container<
      xcluster::XClusterTabletInfo,
      boost::multi_index::indexed_by<
          boost::multi_index::hashed_unique<boost::multi_index::member<
              xcluster::XClusterTabletInfo, xcluster::ProducerTabletInfo,
              &xcluster::XClusterTabletInfo::producer_tablet_info>>,
          boost::multi_index::hashed_non_unique<
              boost::multi_index::tag<TabletTag>,
              boost::multi_index::const_mem_fun<
                  xcluster::XClusterTabletInfo, const TabletId&,
                  &xcluster::XClusterTabletInfo::producer_tablet_id>>>>;

  ProducerConsumerTabletMap producer_consumer_tablet_map_from_master_
      GUARDED_BY(master_data_mutex_);

  std::unordered_set<xrepl::StreamId> streams_with_local_tserver_optimization_
      GUARDED_BY(master_data_mutex_);
  std::unordered_set<xrepl::StreamId> ddl_queue_streams_ GUARDED_BY(master_data_mutex_);

  cdc::StreamSchemaVersionMap stream_schema_version_map_ GUARDED_BY(master_data_mutex_);

  cdc::StreamColocatedSchemaVersionMap stream_colocated_schema_version_map_
      GUARDED_BY(master_data_mutex_);

  // Map of tableId,colocationid -> minimum schema version on consumer.
  typedef std::pair<TableId, ColocationId> TableIdWithColocationId;
  std::unordered_map<TableIdWithColocationId, SchemaVersion, boost::hash<TableIdWithColocationId>>
      min_schema_version_map_ GUARDED_BY(master_data_mutex_);

  scoped_refptr<Thread> run_trigger_poll_thread_;

  std::unordered_map<xcluster::ProducerTabletInfo, std::shared_ptr<XClusterPoller>>
      pollers_map_ GUARDED_BY(pollers_map_mutex_);

  // Removed from pollers_map_ with shutdown still waiting on a replicated DDL. Only accessed from
  // RunThread.
  std::vector<std::shared_ptr<XClusterPoller>> ddl_queue_pollers_with_deferred_shutdown_;

  std::unique_ptr<ThreadPool> thread_pool_;
  std::unique_ptr<rpc::Rpcs> rpcs_;

  std::string log_prefix_;
  client::YBClient& local_client_;

  // map: {replication_group_id : ...}.
  std::unordered_map<
      xcluster::ReplicationGroupId, std::shared_ptr<client::XClusterRemoteClientHolder>>
      remote_clients_ GUARDED_BY(pollers_map_mutex_);
  std::unordered_map<xcluster::ReplicationGroupId, std::vector<HostPort>> uuid_master_addrs_
      GUARDED_BY(master_data_mutex_);
  std::unordered_set<xcluster::ReplicationGroupId> changed_master_addrs_
      GUARDED_BY(master_data_mutex_);

  std::atomic<int32_t> cluster_config_version_ GUARDED_BY(master_data_mutex_) = {-1};

  // This is the cached cluster config version on which the pollers
  // were notified of any changes
  std::atomic<int32_t> last_polled_at_cluster_config_version_ = {-1};

  std::atomic<uint32_t> TEST_num_successful_write_rpcs_{0};

  std::mutex safe_time_update_mutex_;
  MonoTime last_safe_time_published_at_ GUARDED_BY(safe_time_update_mutex_);

  bool xcluster_safe_time_table_ready_ GUARDED_BY(safe_time_update_mutex_) = false;
  std::unique_ptr<client::TableHandle> safe_time_table_ GUARDED_BY(safe_time_update_mutex_);

  XClusterConsumerReplicationErrorCollector error_collector_;

  std::unique_ptr<rocksdb::RateLimiter> rate_limiter_;
  FlagCallbackRegistration rate_limiter_callback_;

  std::unique_ptr<AutoFlagsVersionHandler> auto_flags_version_handler_;

  ConnectToPostgresFunc connect_to_pg_func_;

  GetNamespaceInfoFunc get_namespace_info_func_;

  TserverXClusterContextIf& xcluster_context_;

  scoped_refptr<Counter> metric_apply_failure_count_;

  scoped_refptr<Counter> metric_poll_failure_count_;

  scoped_refptr<Counter> metric_replication_error_count_;

  CdcTablePollerMetrics cdc_table_poller_metrics_;

  std::mutex safe_time_callback_mutex_;
  std::vector<std::function<void()>> safe_time_callbacks_ GUARDED_BY(safe_time_callback_mutex_);

  // The streams whose changes are polled into CDC tables, as last sent by the master.
  cdc::CdcTablePollerRegistryPB cdc_table_registry_ GUARDED_BY(master_data_mutex_);
  std::unordered_map<xrepl::StreamId, cdc::CdcTableStreamEntryPB> cdc_table_streams_
      GUARDED_BY(master_data_mutex_);
  std::atomic<uint64_t> cdc_table_registry_version_{0};

  // Taken by the pollers with their own mutex held, so nothing else is taken with it held.
  mutable std::mutex cdc_table_polling_mutex_ ACQUIRED_AFTER(master_data_mutex_);
  // From cdc_table_registry_, by stream and tablet: the polled tables that the tablet holds, with
  // their replica identities.
  std::unordered_map<
      xrepl::StreamId,
      std::unordered_map<TabletId, std::vector<const cdc::CdcTablePolledTableInfoPB*>>>
      cdc_table_tablet_tables_ GUARDED_BY(cdc_table_polling_mutex_);
  // What cdc_table_tablet_tables_ points into: the registry it was built from.
  std::shared_ptr<const cdc::CdcTablePollerRegistryPB> cdc_table_polling_registry_
      GUARDED_BY(cdc_table_polling_mutex_);
  // By stream, the time that the master has applied the catalog changes of the database up to.
  // Only moves forward. A registry of a later version has every change that an earlier one had,
  // also from another master leader: the changes are persisted before a time that covers them is
  // handed out.
  std::unordered_map<xrepl::StreamId, HybridTime> cdc_table_catalog_safe_times_
      GUARDED_BY(cdc_table_polling_mutex_);

  // What FillCdcTableSafeTimeReport last reported, see CdcTableSafeTimeReportPB.
  std::mutex cdc_table_safe_time_report_mutex_;
  std::map<xrepl::StreamId, std::vector<TabletId>> cdc_table_covered_tablets_
      GUARDED_BY(cdc_table_safe_time_report_mutex_);
  uint64_t cdc_table_cover_seqno_ GUARDED_BY(cdc_table_safe_time_report_mutex_) = 0;
  std::optional<uint64_t> cdc_table_acked_cover_seqno_
      GUARDED_BY(cdc_table_safe_time_report_mutex_);

  // The CDC table pollers read their initial checkpoints from it.
  std::unique_ptr<cdc::CDCStateTable> cdc_state_table_;
  // The CDC table pollers run on their own threads and write at their own rate, so that they do
  // not take either from xCluster. Created by the first CDC table registry. The rate limiter is
  // set under master_data_mutex_ too, but has no GUARDED_BY: its flag callback, which is registered
  // only once it is set, reads it without the mutex.
  std::unique_ptr<ThreadPool> cdc_table_thread_pool_ GUARDED_BY(master_data_mutex_);
  std::unique_ptr<rocksdb::RateLimiter> cdc_table_rate_limiter_;
  FlagCallbackRegistration cdc_table_rate_limiter_callback_;

  const std::string& ts_uuid_;
};

} // namespace tserver
}  // namespace yb
