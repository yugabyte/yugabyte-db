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

#include <memory>
#include <mutex>

#include "yb/cdc/cdc_producer.h"
#include "yb/cdc/cdc_service.proxy.h"
#include "yb/cdc/cdc_service.service.h"
#include "yb/cdc/cdc_types.h"
#include "yb/cdc/cdc_util.h"
#include "yb/cdc/xrepl_metrics.h"
#include "yb/cdc/xrepl_types.h"

#include "yb/master/master_client.fwd.h"

#include "yb/rocksdb/rate_limiter.h"

#include "yb/rpc/rpc.h"
#include "yb/rpc/rpc_context.h"

#include "yb/tablet/tablet_fwd.h"

#include "yb/util/net/net_util.h"
#include "yb/util/one_time_bool.h"
#include "yb/util/semaphore.h"

namespace rocksdb {

class RateLimiter;

}
namespace yb {

class Thread;

namespace cdc {

class CDCServiceContext;
class CDCSDKVirtualWAL;
class CDCStateTableRange;

}  // namespace cdc

namespace client {

class TableHandle;

}

namespace xrepl {

struct StreamTabletStats;

}  // namespace xrepl

namespace cdc {

class CDCStateTable;
struct CDCStateTableEntry;

using CDCServiceProxyMap =
    std::unordered_map<HostPort, std::shared_ptr<CDCServiceProxy>, HostPortHash>;

YB_STRONGLY_TYPED_BOOL(CreateMetricsEntityIfNotFound);

static const char* const kCDCSDKSnapshotDoneKey = "snapshot_done_key";

struct TabletCheckpoint {
  OpId op_id;
  // Timestamp at which the op ID was last updated.
  CoarseTimePoint last_update_time;
  // Timestamp at which stream polling happen.
  int64_t last_active_time;

  bool ExpiredAt(std::chrono::milliseconds duration, std::chrono::time_point<CoarseMonoClock> now) {
    return !IsInitialized(last_update_time) || (now - last_update_time) >= duration;
  }
};

// Maintain each tablet minimum checkpoint info for
// log cache eviction as well as for intent cleanup.
struct TabletCDCCheckpointInfo {
  OpId cdc_op_id = OpId::Max();
  OpId cdc_sdk_op_id = OpId::Invalid();
  MonoDelta cdc_sdk_op_id_expiration = MonoDelta::kZero;
  int64_t cdc_sdk_latest_active_time = 0;
  HybridTime cdc_sdk_safe_time = HybridTime::kInvalid;
};

struct RollbackBarrierInfo {
  int64_t cdc_min_replicated_index;
  OpId cdc_sdk_min_checkpoint_op_id;
  HybridTime cdc_sdk_safe_time;
  MonoDelta cdc_sdk_op_id_expiration;
};

struct ReplicationSlotHashRange {
  ReplicationSlotHashRange() = delete;
  explicit ReplicationSlotHashRange(uint32_t start, uint32_t end)
      : start_range(start), end_range(end) {}

  // Hash range can be between [0,65536).
  uint32_t start_range;
  uint32_t end_range;
};

using TabletIdCDCCheckpointMap = std::unordered_map<TabletId, TabletCDCCheckpointInfo>;
using TabletIdStreamIdSet = std::set<std::pair<TabletId, xrepl::StreamId>>;
using StreamIdSet = std::set<xrepl::StreamId>;
using StreamIdHybridTimeMap = std::unordered_map<xrepl::StreamId, HybridTime>;
using StreamIdActiveTimeMap = std::unordered_map<xrepl::StreamId, uint64_t>;
using TableIdToStreamIdMap =
    std::unordered_map<TableId, std::pair<TabletId, std::unordered_set<xrepl::StreamId>>>;
using RollBackTabletIdCheckpointMap = std::unordered_map<const std::string*, RollbackBarrierInfo>;

// Active times of the replication slots bound to a publication, found in one UpdatePeersAndMetrics
// pass.
//
// When a table is dropped from a publication, a bound slot stops reading it. But the slot keeps
// the table, because the table may be added back. So the table's tablet rows must not expire while
// the slot is still read. For this, a bound slot's tablet rows expire based on the slot's active
// time: the latest active time among all its tablet rows. UpdatePeersAndMetrics saves this time in
// the slot's row.
struct BoundSlotActiveTimes {
  // The active time already saved in each slot's row. Slots whose row has none are left out.
  StreamIdActiveTimeMap existing_active_time;
  // The latest active time among each slot's tablet rows, found in this UpdatePeersAndMetrics pass.
  // UpdateBoundSlotActiveTimes saves it in the slot's row if it is later than the existing one.
  StreamIdActiveTimeMap latest_active_time;

  // For each slot, the later of the two times.
  StreamIdActiveTimeMap Max() const;
};

// Non-exhaustive list of simulated error codes for the errors that can occur in GetChanges().
// Currently these error codes are being employed to test errors retryable by virtual WAL.
#define TEST_SIMULATE_ALL_ERRORS \
  TEST_SIMULATE_ERROR(PeerNotStarted, 0, IllegalState, "Tablet peer is not started yet") \
  TEST_SIMULATE_ERROR( \
      TabletUnavailable, 1, IllegalState, "Tablet not running: tablet object has invalid state") \
  TEST_SIMULATE_ERROR(PeerNotLeader, 2, NotFound, "Not leader for requested tablet id") \
  TEST_SIMULATE_ERROR( \
      PeerNotReadyToServe, 3, LeaderNotReadyToServe, "Not ready to serve requested tablet id") \
  TEST_SIMULATE_ERROR(LogSegmentFooterNotFound, 4, NotFound, "Footer for segment not found") \
  TEST_SIMULATE_ERROR(LogReaderNotInitialized, 5, IllegalState, "LogReader is not initialized")

enum TestSimulateErrorCode : int32_t {
#define TEST_SIMULATE_ERROR(name, value, status_code, message) name = value,
  TEST_SIMULATE_ALL_ERRORS
#undef TEST_SIMULATE_ERROR
      kNumSimulateErrors
};

class CDCServiceImpl : public CDCServiceIf {
 public:
  CDCServiceImpl(
      std::unique_ptr<CDCServiceContext> context,
      const scoped_refptr<MetricEntity>& metric_entity_server, MetricRegistry* metric_registry,
      const std::shared_future<client::YBClient*>& client_future,
      const std::function<int32()>& get_update_peers_interval, bool is_master = false);

  CDCServiceImpl(
      std::unique_ptr<CDCServiceContext> context,
      const scoped_refptr<MetricEntity>& metric_entity_server, MetricRegistry* metric_registry,
      int get_changes_concurrency, const std::shared_future<client::YBClient*>& client_future,
      const std::function<int32()>& get_update_peers_interval, bool is_master = false);

  CDCServiceImpl(const CDCServiceImpl&) = delete;
  void operator=(const CDCServiceImpl&) = delete;

  ~CDCServiceImpl() override;

  void CreateCDCStream(
      const CreateCDCStreamRequestPB* req,
      CreateCDCStreamResponsePB* resp,
      rpc::RpcContext rpc) override;
  void DeleteCDCStream(
      const DeleteCDCStreamRequestPB* req,
      DeleteCDCStreamResponsePB* resp,
      rpc::RpcContext rpc) override;
  void ListTablets(
      const ListTabletsRequestPB* req, ListTabletsResponsePB* resp, rpc::RpcContext rpc) override;
  void GetChanges(
      const GetChangesRequestPB* req, GetChangesResponsePB* resp, rpc::RpcContext rpc) override;
  bool IsReplicationPausedForStream(const std::string& stream_id) const EXCLUDES(mutex_);
  void GetCheckpoint(
      const GetCheckpointRequestPB* req,
      GetCheckpointResponsePB* resp,
      rpc::RpcContext rpc) override;

  // Walsender StartReplication RPCs
  void InitVirtualWALForCDC(
      const InitVirtualWALForCDCRequestPB* req, InitVirtualWALForCDCResponsePB* resp,
      rpc::RpcContext context) override;

  void GetConsistentChanges(
      const GetConsistentChangesRequestPB* req, GetConsistentChangesResponsePB* resp,
      rpc::RpcContext context) override;

  void GetLagMetrics(
      const GetLagMetricsRequestPB* req, GetLagMetricsResponsePB* resp,
      rpc::RpcContext context) override;

  void DestroyVirtualWALForCDC(
      const DestroyVirtualWALForCDCRequestPB* req, DestroyVirtualWALForCDCResponsePB* resp,
      rpc::RpcContext context) override;

  // Destroy a batch of Virtual WAL instances managed by this CDC service.
  // Intended to be called from background jobs and hence only logs warnings in case of errors.
  void DestroyVirtualWALBatchForCDC(const std::vector<uint64_t>& expired_session_ids)
      EXCLUDES(mutex_);

  void UpdateAndPersistLSN(
      const UpdateAndPersistLSNRequestPB* req, UpdateAndPersistLSNResponsePB* resp,
      rpc::RpcContext context) override;

  void ReportCdcTableSlotStats(
      const ReportCdcTableSlotStatsRequestPB* req, ReportCdcTableSlotStatsResponsePB* resp,
      rpc::RpcContext context) override;

  void UpdatePublicationTableList(
    const UpdatePublicationTableListRequestPB* req,
    UpdatePublicationTableListResponsePB* resp, rpc::RpcContext context) override;

  void InvalidateStreamMetadataCache(
      const InvalidateStreamMetadataCacheRequestPB* req,
      InvalidateStreamMetadataCacheResponsePB* resp, rpc::RpcContext context) override;


  Result<TabletCheckpoint> TEST_GetTabletInfoFromCache(const TabletStreamInfo& producer_tablet);

  // Bounds the GetChanges calls in progress; a call that finds it full gets LEADER_NOT_READY.
  Semaphore& TEST_get_changes_rpc_sem() { return get_changes_rpc_sem_; }

  void ProcessEntryForCdcsdk(
      const CDCStateTableEntry& entry, const StreamMetadata& stream_metadata,
      const std::shared_ptr<tablet::TabletPeer>& tablet_peer,
      TabletIdCDCCheckpointMap& tablet_min_checkpoint_map,
      StreamIdSet* slot_entries_to_be_deleted = nullptr,
      const std::unordered_map<NamespaceId, uint64_t>& namespace_to_min_record_id_commit_time =
          std::unordered_map<NamespaceId, uint64_t>{},
      TableIdToStreamIdMap* expired_tables_map = nullptr,
      const StreamIdActiveTimeMap* slot_active_times = nullptr);

  void ProcessEntryForXCluster(
      const CDCStateTableEntry& entry,
      std::unordered_map<TabletId, OpId>& xcluster_tablet_min_opid_map);

  // Update peers in other tablet servers about the latest minimum applied cdc index for a specific
  // tablet.
  void UpdateCdcReplicatedIndex(
      const UpdateCdcReplicatedIndexRequestPB* req,
      UpdateCdcReplicatedIndexResponsePB* resp,
      rpc::RpcContext rpc) override;

  Result<GetLatestEntryOpIdResponsePB> GetLatestEntryOpId(
      const GetLatestEntryOpIdRequestPB& req, CoarseTimePoint deadline) override;

  void BootstrapProducer(
      const cdc::BootstrapProducerRequestPB* req,
      cdc::BootstrapProducerResponsePB* resp,
      rpc::RpcContext rpc) override;

  void GetCDCDBStreamInfo(
      const GetCDCDBStreamInfoRequestPB* req,
      GetCDCDBStreamInfoResponsePB* resp,
      rpc::RpcContext context) override;

  Status UpdateCdcReplicatedIndexEntry(
      const std::string& tablet_id, int64 replicated_index, const OpId& cdc_sdk_replicated_op,
      const MonoDelta& cdc_sdk_op_id_expiration,
      RollBackTabletIdCheckpointMap* rollback_tablet_id_map,
      const HybridTime cdc_sdk_safe_time = HybridTime::kInvalid,
      bool initial_retention_barrier = false,
      tablet::CDCRetentionBarrierMoveSelector barrier_move_selector = {});

  void RollbackCdcReplicatedIndexEntry(
      const std::string& tablet_id, const RollbackBarrierInfo& rollback_info);

  Result<SetCDCCheckpointResponsePB> SetCDCCheckpoint(
      const SetCDCCheckpointRequestPB& req, CoarseTimePoint deadline) override;

  void GetTabletListToPollForCDC(
      const GetTabletListToPollForCDCRequestPB* req,
      GetTabletListToPollForCDCResponsePB* resp,
      rpc::RpcContext context) override;

  void IsBootstrapRequired(
      const IsBootstrapRequiredRequestPB* req,
      IsBootstrapRequiredResponsePB* resp,
      rpc::RpcContext rpc) override;

  void CheckReplicationDrain(
      const CheckReplicationDrainRequestPB* req,
      CheckReplicationDrainResponsePB* resp,
      rpc::RpcContext context) override;

  void Shutdown() override;

  // Gets the associated metrics entity object stored in the additional metadata of the tablet.
  // If the metrics object is not present, then create it if create == true (eg if we have just
  // moved leaders) and not else (used to not recreate deleted metrics).
  Result<std::shared_ptr<xrepl::XClusterTabletMetrics>> GetXClusterTabletMetrics(
      const tablet::TabletPeer& tablet_peer, const xrepl::StreamId& stream_id,
      CreateMetricsEntityIfNotFound create = CreateMetricsEntityIfNotFound::kTrue);
  Result<std::shared_ptr<xrepl::CDCSDKTabletMetrics>> GetCDCSDKTabletMetrics(
      const tablet::TabletPeer& tablet_peer, const xrepl::StreamId& stream_id,
      CreateMetricsEntityIfNotFound create = CreateMetricsEntityIfNotFound::kTrue,
      const std::optional<std::string>& slot_name = std::nullopt);
  // For a tablet polled on the internal stream of a CDC table. Such a stream has these in place
  // of the CDCSDK tablet metrics.
  Result<std::shared_ptr<xrepl::CdcTableStreamTabletMetrics>> GetCdcTableStreamTabletMetrics(
      const tablet::TabletPeer& tablet_peer, const xrepl::StreamId& stream_id,
      CreateMetricsEntityIfNotFound create = CreateMetricsEntityIfNotFound::kTrue);
  // The metrics this tserver publishes for a slot that streams from the CDC table, or null when
  // it publishes none: only the tserver in the slot's cdc_state entry does.
  std::shared_ptr<xrepl::CdcTableSlotMetrics> TEST_GetCdcTableSlotMetrics(
      const xrepl::StreamId& stream_id) EXCLUDES(cdc_table_slot_metrics_mutex_);

  void RemoveXReplTabletMetrics(
      const xrepl::StreamId& stream_id, std::shared_ptr<tablet::TabletPeer> tablet_peer);

  std::shared_ptr<xrepl::CDCServerMetrics> GetCDCServerMetrics() { return server_metrics_; }

  // Returns true if this server is a producer of a valid replication stream.
  bool CDCEnabled();

  // Marks the CDC enable flag as true.
  void SetCDCServiceEnabled();

  bool IsCDCSDKSnapshotDone(const GetChangesRequestPB& req);

  static bool IsCDCSDKSnapshotRequest(const CDCSDKCheckpointPB& req_checkpoint);

  static bool IsCDCSDKSnapshotBootstrapRequest(const CDCSDKCheckpointPB& req_checkpoint);

  // Returns a list of catalog tables which gets streamed. (Currently 'pg_class',
  // 'pg_publication_rel', 'pg_replication_origin' and 'pg_publication' are streamed. When
  // ysql_yb_enable_replication_slot_transactional_ddl is enabled, 'pg_attribute', 'pg_namespace'
  // and 'pg_publication_rel_prpubid_index' are also streamed).
  // 'namespace_id' is the id of namespace on which stream was created.
  static Result<std::vector<TableId>> GetStreamableCatalogTables(const NamespaceId& namespace_id);

  // Returns true if the given table is one of the catalog table which gets streamed.
  // 'namespace_id' is the id of namespace on which stream was created.
  static Result<bool> IsStreamableCatalogTable(
      const TableId& table_id, const NamespaceId& namespace_id);

  // Sets paused producer XCluster streams.
  void SetPausedXClusterProducerStreams(
      const ::google::protobuf::Map<std::string, bool>& paused_producer_stream_ids,
      uint32_t xcluster_config_version);

  uint32_t GetXClusterConfigVersion() const;
  std::vector<xrepl::StreamTabletStats> GetAllStreamTabletStats() const EXCLUDES(mutex_);

  Result<tablet::TabletPeerPtr> GetServingTablet(const TabletId& tablet_id) const;

  void UpdateTabletMetrics(
      const GetChangesResponsePB& resp, const TabletStreamInfo& producer_tablet,
      const std::shared_ptr<tablet::TabletPeer>& tablet_peer, const OpId& op_id,
      const StreamMetadata& stream_metadata, int64_t last_readable_index,
      HaveMoreMessages have_more_messages,
      const CDCThroughputMetrics& throughput_metrics, MonoTime start_time);

  void UpdateTabletXClusterMetrics(
      const GetChangesResponsePB& resp, const TabletStreamInfo& producer_tablet,
      const std::shared_ptr<tablet::TabletPeer>& tablet_peer, const OpId& op_id,
      int64_t last_readable_index, HaveMoreMessages have_more_messages);

  void UpdateTabletCdcTableStreamMetrics(
      const GetChangesResponsePB& resp, const TabletStreamInfo& producer_tablet,
      const std::shared_ptr<tablet::TabletPeer>& tablet_peer, const OpId& op_id,
      int64_t last_readable_index, const CDCThroughputMetrics& throughput_metrics,
      MonoTime start_time);

  void UpdateTabletCDCSDKMetrics(
      const GetChangesResponsePB& resp, const TabletStreamInfo& producer_tablet,
      const std::shared_ptr<tablet::TabletPeer>& tablet_peer,
      const CDCThroughputMetrics& throughput_metrics,
      const std::optional<std::string>& slot_name = std::nullopt);

  // Retrieves the cdc_min_replicated_index for a given tablet.
  // Returns the min index that is still required for xCluster replication.
  // Returns max if the tablet is not replicated by xCluster.
  // Returns 0 if the map is stale.
  int64_t GetXClusterMinRequiredIndex(const TabletId& tablet_id)
      EXCLUDES(xcluster_replication_maps_mutex_);

  // Returns nullopt if the map is stale.
  std::optional<int64_t> TryGetXClusterMinRequiredIndex(const TabletId& tablet_id)
      EXCLUDES(xcluster_replication_maps_mutex_);

  auto GetXClusterMinRequiredIndexFunc() {
    return std::bind_front(&CDCServiceImpl::GetXClusterMinRequiredIndex, this);
  }

  bool HasCDCMasterBgTaskRunOnce() const {
    return cdc_master_bg_task_ran_once_.load(std::memory_order_acquire);
  }

  // Releases the WAL, intent and history retention barriers of the sys catalog tablet on every
  // master. Only called on the master leader.
  Status ReleaseSysCatalogRetentionBarriers();

 private:
  friend class XClusterProducerBootstrap;
  friend class CDCSDKVirtualWAL;
  FRIEND_TEST(CDCServiceTest, TestMetricsOnDeletedReplication);
  FRIEND_TEST(CDCServiceTestMultipleServersOneTablet, TestMetricsAfterServerFailure);
  FRIEND_TEST(CDCServiceTestMultipleServersOneTablet, TestMetricsUponRegainingLeadership);

  class Impl;

  template <class ReqType, class RespType>
  bool CheckOnline(const ReqType* req, RespType* resp, rpc::RpcContext* rpc);

  // For a bound slot, a tablet that looks expired by its own active time is checked again with the
  // slot's active time (see BoundSlotActiveTimes). That time comes from 'slot_active_times' when
  // given. Otherwise it is read from the slot's row.
  Status CheckStreamActive(
      const TabletStreamInfo& producer_tablet, const int64_t& last_active_time_passed = 0,
      const StreamIdActiveTimeMap* slot_active_times = nullptr);

  Status CheckTabletNotOfInterest(
      const TabletStreamInfo& producer_tablet, int64_t last_active_time_passed = 0,
      bool deletion_check = false);

  bool CheckTabletExpiredOrNotOfInterest(
      const TabletStreamInfo& producer_tablet, int64_t last_active_time_passed,
      const StreamIdActiveTimeMap* slot_active_times = nullptr);

  // Returns the slot's active time of a bound slot (see BoundSlotActiveTimes). It comes from
  // 'slot_active_times' when given. Otherwise it is read from the slot's row. Returns nullopt for
  // other streams, and when the slot's row has no active time yet.
  Result<std::optional<uint64_t>> GetActiveTimeOfBoundSlot(
      const xrepl::StreamId& stream_id, const StreamIdActiveTimeMap* slot_active_times);

  Result<int64_t> GetLastActiveTime(
      const TabletStreamInfo& producer_tablet, bool ignore_cache = false);

  Result<OpId> GetLastCheckpoint(
      const TabletStreamInfo& producer_tablet, const CDCRequestSource& request_source,
      const bool ignore_unpolled_tablets = true);

  Result<uint64_t> GetSafeTime(const xrepl::StreamId& stream_id, const TabletId& tablet_id);

  Result<CDCSDKCheckpointPB> GetLastCheckpointFromCdcState(
      const xrepl::StreamId& stream_id, const TabletId& tablet_id,
      const CDCRequestSource& request_source, const TableId& colocated_table_id = "",
      const bool ignore_unpolled_tablets = true);

  Status InsertRowForColocatedTableInCDCStateTable(
      const TabletStreamInfo& producer_tablet, const TableId& colocated_table_id,
      const OpId& commit_op_id, const std::optional<HybridTime>& cdc_sdk_safe_time);

  Status UpdateCheckpointAndActiveTime(
      const TabletStreamInfo& producer_tablet, const OpId& sent_op_id, const OpId& commit_op_id,
      uint64_t last_record_hybrid_time, const std::optional<HybridTime>& cdc_sdk_safe_time,
      const CDCRequestSource& request_source = CDCRequestSource::CDCSDK, bool force_update = false,
      bool is_snapshot = false, const std::string& snapshot_key = "",
      const TableId& colocated_table_id = "", CoarseTimePoint deadline = CoarseTimePoint::max());

  Status UpdateSnapshotDone(
      const xrepl::StreamId& stream_id, const TabletId& tablet_id,
      const TableId& colocated_table_id, const CDCSDKCheckpointPB& cdc_sdk_checkpoint);

  Result<google::protobuf::RepeatedPtrField<master::TabletLocationsPB>> GetTablets(
      const xrepl::StreamId& stream_id,
      bool ignore_errors = false);

  Status CreateCDCStreamForTable(
      const TableId& table_id,
      const std::unordered_map<std::string, std::string>& options,
      const xrepl::StreamId& stream_id);

  void RollbackPartialCreate(const CDCCreationState& creation_state);

  Result<NamespaceId> GetNamespaceId(const std::string& ns_name, YQLDatabase db_type);

  Result<std::shared_ptr<StreamMetadata>> GetStream(
      const xrepl::StreamId& stream_id, RefreshStreamMapOption ops = RefreshStreamMapOption::kNone)
      EXCLUDES(mutex_);

  void RemoveStreamFromCache(const xrepl::StreamId& stream_id);

  Status CheckTabletValidForStream(const TabletStreamInfo& producer_info);

  void TabletLeaderGetChanges(
      const GetChangesRequestPB* req,
      GetChangesResponsePB* resp,
      std::shared_ptr<rpc::RpcContext>
          context,
      std::shared_ptr<tablet::TabletPeer>
          peer);

  void TabletLeaderGetCheckpoint(
      const GetCheckpointRequestPB* req, GetCheckpointResponsePB* resp, rpc::RpcContext* context);

  void UpdateTabletPeersWithMinReplicatedIndex(TabletIdCDCCheckpointMap* tablet_min_checkpoint_map);

  Status UpdateTabletPeerWithCheckpoint(
      const TabletId& tablet_id, TabletCDCCheckpointInfo* tablet_info,
      bool enable_update_local_peer_min_index, bool ignore_rpc_failures = true,
      tablet::CDCRetentionBarrierMoveSelector barrier_move_selector = {});

  Result<client::internal::RemoteTabletPtr> GetRemoteTablet(
      const TabletId& tablet_id, const bool use_cache = true);
  Result<client::internal::RemoteTabletServer*> GetLeaderTServer(
      const TabletId& tablet_id, const bool use_cache = true);
  Status GetTServers(const TabletId& tablet_id,
                     std::vector<client::internal::RemoteTabletServer*>* servers);

  std::shared_ptr<CDCServiceProxy> GetCDCServiceProxy(client::internal::RemoteTabletServer* ts);

  std::shared_ptr<CDCServiceProxy> GetCDCServiceProxy(HostPort hostport);

  OpId GetMinSentCheckpointForTablet(const std::string& tablet_id);

  std::shared_ptr<MemTracker> GetMemTracker(
      const std::shared_ptr<tablet::TabletPeer>& tablet_peer,
      const TabletStreamInfo& producer_info);

  OpId GetMinAppliedCheckpointForTablet(
      const std::string& tablet_id, const client::YBSessionPtr& session);

  Status UpdatePeersCdcMinReplicatedIndex(
      const TabletId& tablet_id, const TabletCDCCheckpointInfo& cdc_checkpoint_min,
      bool ignore_failures = true, bool initial_retention_barrier = false,
      tablet::CDCRetentionBarrierMoveSelector barrier_move_selector = {});

  struct ChildrenTabletMeta {
    TabletStreamInfo parent_tablet_info;
    uint64_t last_replication_time;
    std::shared_ptr<yb::xrepl::GetChangesTabletMetrics> tablet_metric;
  };
  using EmptyChildrenTabletMap =
      std::unordered_map<TabletStreamInfo, ChildrenTabletMeta>;
  using TabletInfoToLastReplicationTimeMap =
      std::unordered_map<TabletStreamInfo, std::optional<uint64_t>>;
  // Helper function for processing metrics of children tablets. We need to find an ancestor tablet
  // that has a last replicated time and use that with our latest op's time to find the full lag.
  void ProcessMetricsForEmptyChildrenTablets(
      const EmptyChildrenTabletMap& empty_children_tablets,
      TabletInfoToLastReplicationTimeMap* cdc_state_tablets_to_last_replication_time);

  // Update metrics async_replication_sent_lag_micros and async_replication_committed_lag_micros.
  // Called periodically default 1s.
  void UpdateMetrics();

  // The periodic update of the GetChangesTabletMetrics of a (stream, tablet) in cdc_state, for
  // an xCluster stream and for the internal stream of a CDC table alike. A split child that has
  // not been polled yet is added to empty_children_tablets instead.
  void UpdateGetChangesTabletLagMetrics(
      const CDCStateTableEntry& entry, const TabletStreamInfo& tablet_info,
      const std::shared_ptr<tablet::TabletPeer>& tablet_peer, bool is_leader,
      const std::shared_ptr<xrepl::GetChangesTabletMetrics>& tablet_metric,
      EmptyChildrenTabletMap* empty_children_tablets);

  // This method runs following tasks when xCluster or CDCSDK is enabled.
  // 1.For every second, it invokes UpdateMetrics()
  // 2.For every minute, it reads the cdc_state table to collect the min checkpoint info for
  //   each tablet. Next, it caches the min checkpoint info for tablets under XCluster replication
  //   then it records the checkpoint info in the tablet if it is under CDCSDK replication.
  void UpdatePeersAndMetrics();

  // Runs periodically on master only. Orchestrates:
  // - computing retention barriers info for the sys_catalog tablet
  // - updating gRPC slot entries' restart time in cdc_state
  // - propagating the retention barriers info to the sys_catalog tablet
  // - cleaning up of expired sys_catalog tables.
  void CDCMasterBgTask();

  // Computes sys_catalog barrier info into TabletCDCCheckpointInfo. Also returns per-gRPC-stream
  // min(cdc_sdk_safe_time) for gRPC slot entry updates. Returns std::nullopt when no CDCSDK
  // stream entry is visible in cdc_state, signalling that there is nothing for the caller to
  // advance or update on this BG task iteration.
  Result<std::optional<std::pair<TabletCDCCheckpointInfo, StreamIdHybridTimeMap>>>
  PopulateSysCatalogTabletCheckPointInfo(TableIdToStreamIdMap* expired_tables_map);

  // Writes computed restart_time values to gRPC slot entries in cdc_state.
  Status UpdateGRPCSlotEntries(const StreamIdHybridTimeMap& grpc_stream_to_min_safe_time);

  Status GetTabletIdsToPoll(
      const xrepl::StreamId stream_id,
      const std::set<TabletId>& active_or_hidden_tablets,
      const std::set<TabletId>& parent_tablets,
      const std::map<TabletId, TabletId>& child_to_parent_mapping,
      std::vector<std::pair<TabletId, CDCSDKCheckpointPB>>* result);

  // This method deletes entries from the cdc_state table that are contained in the set.
  Status DeleteCDCStateTableMetadata(
      const TabletIdStreamIdSet& cdc_state_entries_to_delete,
      const StreamIdSet& slot_entries_to_be_deleted);

  // This method sends an rpc to the master to remove the expired / not of interest tables from the
  // stream metadata and update the checkpoint of cdc_state entries to max.
  Status CleanupExpiredTables(const TableIdToStreamIdMap& expired_tables_map);

  MicrosTime GetLastReplicatedTime(const std::shared_ptr<tablet::TabletPeer>& tablet_peer);

  bool ShouldUpdateMetrics(MonoTime time_since_update_metrics);

  client::YBClient* client();

  // Initialize a new CDCStateTableEntry and adds the tablet stream to tablet_checkpoints_.
  void InitNewTabletStreamEntry(
      const xrepl::StreamId& stream_id, const TabletId& tablet_id,
      std::vector<TabletStreamInfo>* producer_entries_modified,
      std::vector<CDCStateTableEntry>* entries_to_insert);

  Status CreateCDCStreamForNamespace(
      const CreateCDCStreamRequestPB* req,
      CreateCDCStreamResponsePB* resp,
      CoarseTimePoint deadline);

  void RemoveTabletEntriesToBeDeletedByAllStreams(TabletIdCDCCheckpointMap* tablet_checkpoint_map);

  Result<bool> CheckBeforeImageActive(
      const TabletId& tablet_id, const StreamMetadata& stream_metadata,
      const tablet::TabletPeerPtr& tablet_peer);

  // When 'bound_slot_active_times' is given, also fills it in the same scan.
  Result<std::unordered_map<NamespaceId, uint64_t>> GetNamespaceMinRecordIdCommitTimeMap(
      const CDCStateTableRange& table_range, Status* iteration_status,
      StreamIdSet* slot_entries_to_be_deleted,
      BoundSlotActiveTimes* bound_slot_active_times = nullptr);

  Status PopulateTabletCheckPointInfo(
      TabletIdCDCCheckpointMap& cdcsdk_min_checkpoint_map,
      std::unordered_map<TabletId, OpId>& xcluster_tablet_min_opid_map,
      TabletIdStreamIdSet& tablet_stream_to_be_deleted, StreamIdSet& slot_entries_to_be_deleted,
      TableIdToStreamIdMap& expired_tables_map, BoundSlotActiveTimes& bound_slot_active_times);

  // For each bound slot, saves the latest active time of its tablet rows in the slot's row, if it
  // is later than the existing one.
  Status UpdateBoundSlotActiveTimes(const BoundSlotActiveTimes& bound_slot_active_times);

  void AddTableToExpiredTablesMap(
      const tablet::TabletPeerPtr& tablet_peer,
      const xrepl::StreamId& stream_id,
      TableIdToStreamIdMap* expired_tables_map);

  Result<TabletCDCCheckpointInfo> PopulateCDCSDKTabletCheckPointInfo(
      const TabletId& input_tablet_id);

  Status SetInitialCheckPoint(
      const OpId& checkpoint, const std::string& tablet_id,
      const std::shared_ptr<tablet::TabletPeer>& tablet_peer,
      HybridTime cdc_sdk_safe_time = HybridTime::kInvalid);

  Status UpdateChildrenTabletsOnSplitOpForXCluster(
      const TabletStreamInfo& producer_tablet, const consensus::ReplicateMsg& split_op_msg);

  Status UpdateChildrenTabletsOnSplitOpForCDCSDK(const TabletStreamInfo& info);

  // Get enum map from the cache.
  Result<EnumOidLabelMap> GetEnumMapFromCache(const NamespaceName& ns_name, bool cql_namespace);

  // Update enum map in cache if required and get it.
  Result<EnumOidLabelMap> UpdateEnumCacheAndGetMap(
      const NamespaceName& ns_name, bool cql_namespace);

  // Update enum map in cache.
  Result<EnumOidLabelMap> UpdateEnumMapInCacheUnlocked(const NamespaceName& ns_name)
      REQUIRES(mutex_);

  // Get composite attributes map from the cache.
  Result<CompositeAttsMap> GetCompositeAttsMapFromCache(
      const NamespaceName& ns_name, bool cql_namespace);

  // Update composite attributes map in cache if required and get it.
  Result<CompositeAttsMap> UpdateCompositeCacheAndGetMap(
      const NamespaceName& ns_name, bool cql_namespace);

  // Update composite map in cache.
  Result<CompositeAttsMap> UpdateCompositeMapInCacheUnlocked(const NamespaceName& ns_name)
      REQUIRES(mutex_);

  void AddTabletCheckpoint(OpId op_id, const xrepl::StreamId& stream_id, const TabletId& tablet_id);

  // Validates the passed in AutoFlags config version and returns error if it does not match the
  // local universe. Returns true if the check passed, and false if it failed. Sets
  // AUTO_FLAGS_CONFIG_VERSION_MISMATCH error and the local_auto_flags_config_version in the resp
  // when the config version does not match.
  bool ValidateAutoFlagsConfigVersion(
      const GetChangesRequestPB& req, GetChangesResponsePB& resp, rpc::RpcContext& context);

  void LogGetChangesLagForCDCSDK(
      const xrepl::StreamId& stream_id, const GetChangesResponsePB& resp);

  void UpdateXClusterReplicationMaps(
    std::unordered_map<TabletId, OpId> new_map,
    const MonoTime& last_refresh_time) EXCLUDES(xcluster_replication_maps_mutex_);

  // Returns a map containing stream-ids and their restart time for all the replication slots.
  // When 'slot_active_times' is given, also fills it with the active time saved in each slot's row.
  Result<StreamIdHybridTimeMap> GetStreamIdToRestartTimeMap(
      const CDCStateTableRange& table_range, Status* iteration_status,
      StreamIdActiveTimeMap* slot_active_times = nullptr);

  // Sets the active_pid of the slot entry of the VirtualWAL's stream, along with the VirtualWAL's
  // instance id.
  Status PersistActivePidInSlotEntry(const CDCSDKVirtualWAL& virtual_wal, uint64_t active_pid);

  // Resets active_pid only if the slot's cdc_state entry still holds this VirtualWAL's instance id.
  Status ResetActivePidInSlotEntry(const CDCSDKVirtualWAL& virtual_wal);

  void set_cdc_master_bg_task_ran_once() {
    if (!cdc_master_bg_task_ran_once_.load(std::memory_order_relaxed)) {
      cdc_master_bg_task_ran_once_.store(true, std::memory_order_release);
    }
  }

  rpc::Rpcs rpcs_;

  std::unique_ptr<CDCServiceContext> context_;

  MetricRegistry* metric_registry_;

  std::shared_ptr<xrepl::CDCServerMetrics> server_metrics_;

  // Publishes the metrics of a slot that streams from the CDC table, from its cdc_state entry.
  // The lags are measured to now: they grow while the slot has no walsender to move it.
  Status PublishCdcTableSlotMetrics(const CDCStateTableEntry& slot_entry)
      EXCLUDES(cdc_table_slot_metrics_mutex_);
  // Publishes the metrics of the slots whose entries name this tserver, and stops publishing
  // those of every other slot: its walsender moved to another tserver, or it was dropped.
  void UpdateCdcTableSlotMetrics(const std::vector<CDCStateTableEntry>& slot_entries)
      EXCLUDES(cdc_table_slot_metrics_mutex_);

  std::mutex cdc_table_slot_metrics_mutex_;
  std::unordered_map<xrepl::StreamId, std::shared_ptr<xrepl::CdcTableSlotMetrics>>
      cdc_table_slot_metrics_ GUARDED_BY(cdc_table_slot_metrics_mutex_);

  // Prevents GetChanges "storms" by rejecting when all permits have been acquired.
  Semaphore get_changes_rpc_sem_;

  // Used to protect tablet_checkpoints_ and stream_metadata_ maps.
  mutable rw_spinlock mutex_;

  // Held across the read and the write of the checkpoint of the sys catalog tablet in cdc_state
  // for an internal stream of the CDC table, which must not go back. See
  // UpdateCheckpointAndActiveTime.
  std::mutex cdc_table_sys_catalog_checkpoint_mutex_;

  std::unique_ptr<rocksdb::RateLimiter> rate_limiter_;

  std::unique_ptr<Impl> impl_;

  const std::shared_future<client::YBClient*>& client_future_;

  // Lambda to get the update peers and metrics frequency interval.
  std::function<int32()> get_update_peers_interval_;

  std::unique_ptr<CDCStateTable> cdc_state_table_;

  std::unordered_map<xrepl::StreamId, std::shared_ptr<StreamMetadata>> stream_metadata_
      GUARDED_BY(mutex_);

  // Map of namespace name to (map of enum oid to enumlabel).
  EnumLabelCache enumlabel_cache_ GUARDED_BY(mutex_);

  // Map of namespace name to (map of type id to attributes).
  CompositeTypeCache composite_type_cache_ GUARDED_BY(mutex_);

  // Map of HostPort -> CDCServiceProxy. This is used to redirect requests to tablet leader's
  // CDC service proxy.
  CDCServiceProxyMap cdc_service_map_ GUARDED_BY(mutex_);

  bool is_master_ = false;

  std::atomic<bool> cdc_master_bg_task_ran_once_{false};

  // Thread with a few functions:
  //
  // Read the cdc_state table and get the minimum checkpoint for each tablet
  // and then, for each tablet this tserver is a leader, update the log minimum cdc replicated
  // index so we can use this information to correctly keep log files that are needed so we
  // can continue replicating cdc records. This runs periodically to handle
  // leadership changes (FLAGS_update_min_cdc_indices_interval_secs).
  // TODO(hector): It would be better to do this update only when a local peer becomes a leader.
  //
  // Periodically update lag metrics (FLAGS_update_metrics_interval_ms).
  scoped_refptr<Thread> update_peers_and_metrics_thread_;

  // Thread for master-only periodic function that updates gRPC slot entries and
  // sys_catalog retention barriers.
  scoped_refptr<Thread> cdc_master_bg_task_thread_;

  std::shared_ptr<std::unordered_set<TabletStreamInfo>> last_seen_tablet_stream_entries_;

  // True when the server is a producer of a valid replication stream.
  std::atomic<bool> cdc_enabled_{false};

  std::unordered_set<std::string> paused_xcluster_producer_streams_ GUARDED_BY(mutex_);

  uint32_t xcluster_config_version_ GUARDED_BY(mutex_) = 0;

  // Map of session_id (uint64) to VirtualWAL instance.
  std::unordered_map<uint64_t, std::shared_ptr<CDCSDKVirtualWAL>> session_virtual_wal_
      GUARDED_BY(mutex_);

  // Map of streamId to session_id (uint64) for which VirtualWAL instance was created.
  std::unordered_map<xrepl::StreamId, uint64_t> stream_to_session_;

  mutable rw_spinlock xcluster_replication_maps_mutex_;

  // Cached minimum opid for each tablet under xCluster replication.
  std::unordered_map<TabletId, OpId> xcluster_tablet_min_opid_map_
      GUARDED_BY(xcluster_replication_maps_mutex_);

  MonoTime xcluster_map_last_refresh_time_ GUARDED_BY(xcluster_replication_maps_mutex_) =
      MonoTime::Min();

  OneTimeBool shutting_down_;
};

}  // namespace cdc
}  // namespace yb
