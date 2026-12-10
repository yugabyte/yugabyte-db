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

#include <optional>
#include <queue>
#include <unordered_set>

#include "yb/cdc/cdc_service.h"
#include "yb/cdc/cdc_service.pb.h"
#include "yb/cdc/cdcsdk_unique_record_id.h"
#include "yb/cdc/xrepl_types.h"
#include "yb/common/entity_ids_types.h"
#include "yb/common/opid.h"
#include "yb/util/monotime.h"
#include "yb/util/net/net_util.h"

namespace yb {

namespace cdc {

class CDCSDKVirtualWAL {
 public:
  explicit CDCSDKVirtualWAL(
      CDCServiceImpl* cdc_service, const xrepl::StreamId& stream_id, const uint64_t session_id,
      ReplicationSlotLsnType lsn_type, const uint64_t consistent_snapshot_time);

  using RecordInfo =
      std::pair<std::shared_ptr<CDCSDKUniqueRecordID>, std::shared_ptr<CDCSDKProtoRecordPB>>;

  using TabletRecordInfoPair = std::pair<TabletId, RecordInfo>;

  using RetryableErrorPattern = std::pair<Status::Code, std::string>;
  // Pairs of error code and error msg pattern used to identify errors that will be retried.
  // Everytime a new error is made retriable for virtual WAL by adding it to
  // kRetryableErrorPatterns, it should also be added to the test
  // CDCSDKConsumptionConsistentChangesTest.TestRetryableErrorsNotSentToWalsender
  inline static const std::vector<RetryableErrorPattern> kRetryableErrorPatterns = {
      {Status::Code::kIllegalState, "is not started yet"},
      {Status::Code::kIllegalState, "Tablet not running"},
      {Status::Code::kNotFound, "Not leader for"},
      {Status::Code::kLeaderNotReadyToServe, "Not ready to serve"},
      {Status::Code::kNotFound, "Footer for segment"},
      {Status::Code::kIllegalState, "LogReader is not initialized"}};

  Status InitVirtualWALInternal(
      std::unordered_set<TableId> table_list,
      const std::unordered_map<uint32_t, uint32_t>& oid_to_relfilenode, const HostPort hostport,
      const CoarseTimePoint deadline, std::unique_ptr<ReplicationSlotHashRange> slot_hash_range,
      const std::unordered_set<uint32_t>& publications_list, bool pub_all_tables,
      const std::unordered_set<uint32_t>& parent_partition_table_oids,
      bool parent_partition_table_oids_known);

  Status GetConsistentChangesInternal(
      GetConsistentChangesResponsePB* resp, const HostPort hostport,
      const CoarseTimePoint deadline);

  // Returns the actually persisted restart_lsn.
  Result<uint64_t> UpdateAndPersistLSNInternal(
      const uint64_t confirmed_flush_lsn, const uint64_t restart_lsn_hint,
      const bool use_vwal_safe_time = false);

  Status UpdatePublicationTableListInternal(
      const std::unordered_set<TableId>& new_tables,
      const std::unordered_map<uint32_t, uint32_t>& new_oid_to_relfilenode, const HostPort hostport,
      const CoarseTimePoint deadline,
      const std::unordered_set<uint32_t>& parent_partition_table_oids,
      std::optional<bool> parent_partition_table_oids_known);

  xrepl::StreamId GetStreamId();

  std::vector<TabletId> GetTabletIdsFromVirtualWAL();

 private:
  struct GetChangesRequestInfo {
    uint64_t safe_hybrid_time;
    int32_t wal_segment_index;
    int64_t max_index_in_sort_window;

    // The following fields will be used to populate from_cdc_sdk_checkpoint object of the next
    // GetChanges RPC call.
    OpId from_op_id;
    std::string key;
    int32_t write_id;

    std::string ToString() const;
  };

  // For explict checkpointing, we only require a subset of fields defined in GetChangesRequestInfo
  // object. Hence, instead of reusing GetChangesRequestInfo object, we have defined a separate
  // object that will only hold enough information required for explicit checkpoint.
  struct LastSentGetChangesRequestInfo {
    OpId from_op_id;
    uint64_t safe_hybrid_time;
    std::string ToString() const;
  };

  struct CommitRecordMetadata {
    uint64_t commit_lsn;
    uint64_t commit_txn_id;
    std::shared_ptr<CDCSDKUniqueRecordID> commit_record_unique_id;
    uint64_t last_pub_refresh_time;
  };

  // Custom comparator to sort records in the TabletRecordPriorityQueue by comparing their unique
  // record IDs.
  struct CompareCDCSDKProtoRecords {
    bool operator()(
        const TabletRecordInfoPair& new_record, const TabletRecordInfoPair& old_record) const;
  };

  struct GetConsistentChangesRespMetadata {
    int begin_records = 0;
    int commit_records = 0;
    int insert_records = 0;
    int update_records = 0;
    int delete_records = 0;
    int ddl_records = 0;
    std::unordered_set<uint32_t> txn_ids;
    uint32_t min_txn_id = std::numeric_limits<uint32_t>::max();
    uint32_t max_txn_id = 0;
    uint64_t min_lsn = std::numeric_limits<uint64_t>::max();
    uint64_t max_lsn = 0;
    bool is_last_txn_fully_sent = false;
    bool contains_publication_refresh_record = false;
    std::map<uint32_t, std::pair<uint64_t, int>> txn_id_to_ct_records_map_;
  };

  using TabletRecordPriorityQueue = std::priority_queue<
      TabletRecordInfoPair, std::vector<TabletRecordInfoPair>, CompareCDCSDKProtoRecords>;

  Status GetTabletListAndCheckpoint(
      const TableId table_id, const HostPort hostport, const CoarseTimePoint deadline,
      const TabletId& parent_tablet_id = "", uint64_t min_safe_hybrid_time = 0);

  void EraseTabletPollingState(const TabletId& tablet_id);

  // True if the tablet is parked for drop and has nothing left at or before its cutoff, including
  // the unfetched rest of a transaction it is partway through.
  bool IsPendingDropDrained(const TabletId& tablet_id) const;

  // True if commit_time falls in a window during which the tablet's tables were out of the
  // publication. Drops windows the tablet has moved past.
  bool SkipRecordInUnpublishedWindow(const TabletId& tablet_id, uint64_t commit_time);

  Status UpdateTabletMapsOnSplit(
      const TabletId& parent_tablet_id,
      const std::vector<std::pair<TabletId, GetChangesRequestInfo>>
          children_tablet_to_next_req_info);

  Status GetChangesInternal(
      const std::unordered_set<TabletId> tablet_to_poll_list, const HostPort hostport,
      const CoarseTimePoint deadline);

  Status PopulateGetChangesRequest(const TabletId& tablet_id, GetChangesRequestPB* req);

  Status AddRecordsToTabletQueue(const TabletId& tablet_id, const GetChangesResponsePB* resp);

  Status UpdateTabletCheckpointForNextRequest(
      const TabletId& tablet_id, const GetChangesResponsePB* resp);

  Status AddRecordToVirtualWalPriorityQueue(
      const TabletId& tablet_id, TabletRecordPriorityQueue* sorted_records);

  Result<TabletRecordInfoPair> GetNextRecordToBeShipped(
      TabletRecordPriorityQueue* sorted_records, std::vector<TabletId>* empty_tablet_queues,
      const HostPort hostport, const CoarseTimePoint deadline);

  Result<TabletRecordInfoPair> FindConsistentRecord(
      TabletRecordPriorityQueue* sorted_records, std::vector<TabletId>* empty_tablet_queues,
      const HostPort hostport, const CoarseTimePoint deadline);

  Status InitLSNAndTxnIDGenerators(const CDCStateTableEntry& slot_entry);

  Result<uint64_t> GetRecordLSN(const std::shared_ptr<CDCSDKUniqueRecordID>& curr_unique_record_id);

  Result<uint32_t> GetRecordTxnID(
      const std::shared_ptr<CDCSDKUniqueRecordID>& curr_unique_record_id);

  Status AddEntryForBeginRecord(const RecordInfo& record_id_to_record);

  void MoveAbortedSubtxnsToResponse(RowMessage* row_message, GetConsistentChangesResponsePB* resp);

  Status TruncateMetaMap(const uint64_t restart_lsn);

  Status UpdateSlotEntryInCDCState(
      const uint64_t confirmed_flush_lsn, const CommitRecordMetadata& record_metadata,
      const bool use_vwal_safe_time = false, const uint64_t last_trimmed_pub_refresh_time = 0);

  void ResetCommitDecisionVariables();

  Status CreatePublicationRefreshTabletQueue();

  Status UpdatePubRefreshInfoInCDCState(bool update_pub_refresh_times);

  Status PushPublicationRefreshRecord(uint64_t pub_refresh_time, bool should_apply);

  Status PushNextPublicationRefreshRecord();

  std::set<uint64_t> ParsePubRefreshTimes(const std::string& pub_refresh_times_str);

  std::pair<uint64_t, bool> ParseLastDecidedPubRefreshTime(
      const std::string& last_decided_pub_refresh_time_str);

  std::string GetPubRefreshTimesString();

  std::string GetLastDecidedPubRefreshTimeString();

  std::vector<TabletId> GetTabletsForTable(const TableId& table_id);

  Status ValidateTablesToBeAddedPresentInStream(
      const std::unordered_set<TableId>& tables_to_be_added, const CoarseTimePoint deadline);

  std::string LogPrefix() const;

  bool IsTabletEligibleForVWAL(
      const std::string& tablet_id, const PartitionPB& tablet_partition_pb);

  Status CheckHashRangeConstraints(const CDCStateTableEntry& slot_entry);

  // Validates that the tablets in the response jointly cover every partition key the slot is
  // responsible for (either the whole key space or slot_hash_range_).
  Status ValidateTabletListCoverage(
      const TableId& table_id, const GetTabletListToPollForCDCResponsePB& resp) const;

  Status ValidateAndUpdateVWALSafeTime(const CDCSDKUniqueRecordID& popped_record);

  Status UpdateRestartTimeIfRequired();

  // The catalog change behind a publication refresh, as detected from a sys catalog record.
  enum class PubRefreshTrigger {
    kNone,
    // A pg_publication_rel row added or removed: ALTER PUBLICATION ADD / DROP / SET TABLE, or a
    // member table dropped.
    kPublicationTableChanged,
    // A pg_publication row updated: ALTER PUBLICATION SET (...), RENAME, OWNER.
    kPublicationUpdated,
    // A relation created under a FOR ALL TABLES publication.
    kTableCreated,
    kTableRewritten,
    kTableDropped,
    kReplicationOriginChanged,
    // A pg_inherits row added or removed under a published partitioned table: ATTACH / DETACH /
    // CREATE TABLE ... PARTITION OF. Takes the explicit-ALTER path so the walsender resets its
    // per-relation publish caches.
    kPartitionHierarchyChanged,
  };

  PubRefreshTrigger DeterminePubRefreshFromMasterRecord(const RecordInfo& record_info);

  bool IsCatalogTableEligibleForCDC(const TableId& table_id) const;

  bool IsDmlOnPgCatalogTableForDetectingDDL(
      const std::shared_ptr<CDCSDKProtoRecordPB>& record) const;

  std::optional<TableId> GetPublishedTableIdForOid(uint32_t oid) const;

  Result<std::optional<TableId>> GetPublishedTableIdFromPgCatalogRecord(
      const std::shared_ptr<CDCSDKProtoRecordPB>& record) const;

  Status AddSyntheticDDLRecordFromCatalogDML(
      const std::shared_ptr<CDCSDKProtoRecordPB>& record, GetConsistentChangesResponsePB* resp,
      GetConsistentChangesRespMetadata* metadata, uint64_t* resp_records_size);

  bool ShouldPopulateExplicitCheckpoint();

  bool CheckForTableRewriteOrDrop(std::shared_ptr<CDCSDKProtoRecordPB> record);

  void UpdateOidToRelfilenodeMap(
      const std::unordered_map<uint32_t, uint32_t>& new_oid_to_relfilenode);

  std::shared_ptr<CDCServiceProxy> GetCDCServiceProxy(HostPort hostport);

  CDCServiceImpl* cdc_service_;

  // The proxy to the CDC service. This is used to call GetChanges locally.
  // Only applicable when cdc_enable_local_get_changes is enabled.
  // This is initialized when the first call to GetCDCServiceProxy is made.
  std::shared_ptr<CDCServiceProxy> local_cdc_service_proxy_{nullptr};

  xrepl::StreamId stream_id_;

  uint64_t vwal_session_id_;

  std::string log_prefix_;

  std::unordered_set<TableId> publication_table_list_;

  // Removed tablet -> removal HT. Polled only to finish a transaction at the removal HT; records up
  // to it still ship, later ones stay queued in case the table is re-added.
  std::unordered_map<TabletId, uint64_t> tablets_pending_drop_from_poll_;

  // Re-added tablet -> (removal HT, re-add HT - 1] windows whose records are skipped.
  std::unordered_map<TabletId, std::vector<std::pair<uint64_t, uint64_t>>>
      tablet_unpublished_windows_;

  // The primary requirement of this map is to efficiently retrieve the table_id of a tablet
  // whenever we plan to call GetTabletListToPoll on a tablet to get children tablets when it is
  // split. It is safe to get the first element of the corresponsding set. Note that, tablet entry
  // for colocated tables can have a set with more than 1 element. But this map will never be used
  // in the case of a tablet hosting colocated tables since such a tablet is never expected to
  // split.
  std::unordered_map<TabletId, std::unordered_set<TableId>> tablet_id_to_table_id_map_;

  const std::string kPublicationRefreshTabletID = "publication_refresh_tablet_id";

  // This dummy txn ID will be set in a pub refresh record, if the value of the flag
  // cdcsdk_enable_dynamic_table_support is true corresponding to the record.
  const std::string kDummyTransactionID = "dummy_transaction_id";

  // Tablet queues hold the records received from GetChanges RPC call on their respective tablets.
  std::unordered_map<TabletId, std::queue<std::shared_ptr<CDCSDKProtoRecordPB>>> tablet_queues_;

  // The next set of fields (last_seen_lsn_, last_seen_txn_id_, last_seen_unique_record_id_) hold
  // metadata (LSN/txnID/UniqueRecordId) about the record that has been last added to a
  // GetConsistentChanges response.
  uint64_t last_seen_lsn_;
  uint32_t last_seen_txn_id_;
  std::shared_ptr<CDCSDKUniqueRecordID> last_seen_unique_record_id_;
  TabletId last_shipped_record_tablet_id = "";

  // This will hold the restart_lsn value received in the UpdateAndPersistLSN RPC call. It will
  // initialised by the restart_lsn stores in the cdc_state's entry for slot.
  uint64_t last_received_restart_lsn;

  // This will hold the confirmed_flush_lsn value received in the UpdateAndPersistLSN RPC call. It
  // will initialised by the confirmed_flush_lsn stores in the cdc_state's entry for slot.
  uint64_t last_received_confirmed_flush_lsn_;

  // Set to true when a BEGIN record is shipped. Reset to false after we ship the commit record for
  // the pg_txn.
  bool is_txn_in_progress = false;

  // Set to true when we are able to generate an LSN for the commit record held by
  // curr_active_txn_commit_record. Reset to false after we ship the commit record.
  bool should_ship_commit = false;

  // Holds the 1st commit record of a pg_txn. Reset to false after shipping the held commit record.
  std::shared_ptr<TabletRecordInfoPair> curr_active_txn_commit_record = nullptr;

  // This will hold the latest publication refresh time that was acknowledged, i.e
  // last_pub_refresh_time is the maximum value of pub refresh time that is less than restart commit
  // time.
  uint64_t last_pub_refresh_time;

  // This will hold the list of publication refresh times at which publication's tables list was
  // refreshed, but have not yet been acknowledged, i.e the list of applied pub refresh times with
  // value greater than or equal to the restart commit time.
  std::set<uint64_t> pub_refresh_times;

  // This will hold the commit time of the last pub refresh record pushed into the pub refresh
  // queue, along with the value of the flag cdcsdk_enable_dynamic_table_support corresponding to
  // the record. In other words, this holds the last decided pub refresh time along with the
  // decision whether to perform pub refresh at that time or not.
  std::pair<uint64_t, bool> last_decided_pub_refresh_time;

  // This map stores all information for the next GetChanges call on a per tablet basis except for
  // the explicit checkpoint. The key is the tablet id. The value is a struct used to populate the
  // from_cdc_sdk_checkpoint field, safe_hybrid_time and wal_segment_index fields of the
  // GetChangesRequestPB of the next GetChanges RPC call.
  std::unordered_map<TabletId, GetChangesRequestInfo> tablet_next_req_map_;

  // This map stores all relevant PB objects sent in the last GetChanges call on a per tablet basis
  // except for the explicit checkpoint. The primary usage of this map is to populate the
  // explicit_cdc_sdk_checkpoint field of the GetChangesRequestPB of the next GetChanges RPC
  // call. Also refer description on the last_sent_req_for_begin_map (part of
  // CommitMetadataAndLastSentRequest struct).
  std::unordered_map<TabletId, LastSentGetChangesRequestInfo> tablet_last_sent_req_map_;

  // Stores the commit metadata of last shipped commit
  // record in GetConsistentChanges response.
  CommitRecordMetadata last_shipped_commit;

  struct CommitMetadataAndLastSentRequest {
    // The metadata values for COMMIT record will be persisted in the cdc_state entry representing
    // the replication slot on receiving feedback from Walsender via the UpdateAndPersistLSN RPC
    // call. These persisted values will then be used to initialise LSN & txnID generators on
    // restarts.
    CommitRecordMetadata record_metadata;

    // For each BEGIN record that is shipped, we want to store the last sent GetChanges request on
    // each tablet so that we can re-assemble the transaction if there was a restart since the
    // client hasnt completely acknowledged the transaction we may or may not have shipped.
    // Therefore, we will simply store a copy of tablet_last_sent_req_map_ while shipping a BEGIN
    // record. If the client acknowledges the entire transaction, we'll use the corresponding BEGIN
    // record's request information to send an explicit checkpoint in the next GetChanges call.
    std::unordered_map<TabletId, LastSentGetChangesRequestInfo> last_sent_req_for_begin_map;
  };

  // ordered map in increasing order of LSN of commit record.
  std::map<uint64_t, CommitMetadataAndLastSentRequest> commit_meta_and_last_req_map_;

  // Store the LSN type the replication slot is created with.
  ReplicationSlotLsnType slot_lsn_type_;

  // Slot's hash range for tablets with end range being exclusive. Tablets whose start hash range
  // falls within these ranges will be polled.
  std::unique_ptr<ReplicationSlotHashRange> slot_hash_range_;

  uint64_t consistent_snapshot_time_;

  // The Virtual WAL safe time is a threshold time, whereby the records having commit time lesser
  // than this will be filtered out. LSN will not be generated for such records. It is calculated as
  // the commit time of the last commit record or the safepoint record popped from the priority
  // queue.
  HybridTime virtual_wal_safe_time_ = HybridTime::kInvalid;

  // The time at which slot entry was last read to compare restart lsn with the last shipped lsn.
  HybridTime last_restart_lsn_read_time_ = HybridTime::kInvalid;

  // The table ID of pg_class catalog table for the database on which virtual WAL is polling.
  TableId pg_class_table_id_;

  // The table ID of pg_attribute catalog table for the database on which virtual WAL is polling.
  // Only populated when ysql_yb_enable_replication_slot_transactional_ddl is enabled.
  TableId pg_attribute_table_id_;

  // The table ID of pg_namespace catalog table for the database on which virtual WAL is polling.
  // Only populated when ysql_yb_enable_replication_slot_transactional_ddl is enabled.
  TableId pg_namespace_table_id_;

  // The table ID of pg_publication_rel catalog table for the database on which virtual WAL is
  // polling.
  TableId pg_publication_rel_table_id_;

  // The table ID of pg_publication_rel_prpubid_index. Only populated when transactional DDL is
  // enabled.
  TableId pg_publication_rel_prpubid_index_table_id_;

  // The table ID of pg_replication_origin catalog.
  TableId pg_replication_origin_table_id_;

  // The table ID of pg_publication catalog table for the database on which virtual WAL is polling.
  TableId pg_publication_table_id_;

  // The table ID of pg_inherits catalog table for the database on which virtual WAL is polling.
  // Used to detect partition attach/detach operations.
  TableId pg_inherits_table_id_;

  // OIDs of partitioned (parent) tables in the publication. Passed from walsender during InitVWAL.
  // Used to filter pg_inherits changes so that only ATTACH/DETACH of partitions belonging to
  // published partitioned tables trigger a publication refresh.
  std::unordered_set<uint32_t> parent_partition_table_oids_;

  // True when parent_partition_table_oids_ was populated by a walsender that knows the field
  // (even if empty).
  bool parent_partition_table_oids_known_ = false;

  // True when this stream polls pg_inherits: created with the dynamic partition tables flag on,
  // implicit refresh, not FOR ALL TABLES. Gates the refresh-time start point and parking of
  // removed tablets, so other streams keep their previous behavior.
  bool poll_pg_inherits_ = false;

  // The PG database OID for the namespace on which this virtual WAL is polling.
  uint32_t pg_database_oid_ = 0;

  // The list of publication OIDs that are being polled by the virtual WAL.
  std::unordered_set<uint32_t> publications_list_;

  // Indicates whether any of the publications being polled is an "ALL TABLES" publication.
  bool pub_all_tables_ = false;

  // The commit time of the last (latest) DDL record encountered by the virtual WAL.
  HybridTime last_seen_ddl_commit_time_ = HybridTime::kInvalid;

  // The last slot restart time which was updated in the cdc_state table.
  HybridTime last_persisted_record_id_commit_time_;

  // Maintains the mapping between table's PG OID and relfilenode. This is used in detecting DDLs
  // that cause table rewrites.
  std::unordered_map<uint32_t, uint32_t> oid_to_relfilenode_;

  // This decides whether to use pub refresh mechanism or to the mechanism to poll the sys catalog
  // tablet for determining changes to the publication.
  bool detect_publication_changes_implicitly_ = false;

  // Set on a pub-refresh slot that is being prepared for conversion to an implicit slot. No change
  // committed after it is shipped, since it would be shipped again after the conversion with an
  // LSN computed for an implicit slot.
  HybridTime implicit_conversion_stop_time_ = HybridTime::kInvalid;
};

}  // namespace cdc
}  // namespace yb
