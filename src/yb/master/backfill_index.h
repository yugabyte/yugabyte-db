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

#include <float.h>

#include <chrono>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <boost/mpl/and.hpp>

#include "yb/ash/wait_state.h"
#include "yb/common/entity_ids.h"
#include "yb/common/transaction.h"
#include "yb/dockv/partition.h"

#include "yb/gutil/integral_types.h"
#include "yb/gutil/ref_counted.h"

#include "yb/master/async_rpc_tasks_base.h"
#include "yb/master/catalog_entity_info.h"
#include "yb/master/ysql_ddl_verification_task.h"

#include "yb/qlexpr/index.h"

#include "yb/server/monitored_task.h"

#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/locks.h"
#include "yb/util/monotime.h"
#include "yb/util/shared_lock.h"
#include "yb/util/status_fwd.h"
#include "yb/util/tostring.h"
#include "yb/util/type_traits.h"

#include "yb/tserver/tserver_admin.pb.h"

namespace yb {
namespace master {

class CatalogManager;

// Implements a multi-stage alter table. As of Dec 30 2019, used for adding an
// index to an existing table, such that the index can be backfilled with
// historic data in an online manner.
//
class MultiStageAlterTable {
 public:
  // Advance a YSQL index from WRITE_AND_DELETE to DO_BACKFILL on postgres's request through
  // CatalogManager::BackfillIndex, and alert tservers.  The backfill launches from
  // HandleSchemaVersionReported once every tablet has applied the new permission.  If
  // requester_transaction is provided, it is stored so that the backfill can monitor the liveness
  // of the PG backend that initiated it.
  static Status AdvanceYsqlIndexToBackfill(
      CatalogManager* mgr, const scoped_refptr<TableInfo>& indexed_table,
      uint32_t current_version, const LeaderEpoch& epoch,
      std::optional<TransactionMetadata> requester_transaction);

  // Advance YCQL indexes through the multi stage permission state machine
  // (INDEX_PERM_DELETE_ONLY -> INDEX_PERM_WRITE_AND_DELETE -> INDEX_PERM_DO_BACKFILL, and
  // the removal stages), launching backfill or deletion when an index reaches the
  // corresponding permission.  Driven by the yb-admin backfill trigger through
  // CatalogManager::LaunchBackfillIndexForTable, so backfill deferrals are ignored: launching
  // deferred backfills is what the trigger is for.
  static Status AdvanceYcqlIndexPermissions(
      CatalogManager* mgr, const scoped_refptr<TableInfo>& indexed_table,
      uint32_t current_version, const LeaderEpoch& epoch);

  // React to all tablets having applied the given schema version: continue the permission
  // state machine for YCQL, resume or launch pending backfills, and clear the fully applied
  // state when there is nothing left to do.
  static Status HandleSchemaVersionReported(
      CatalogManager* mgr, const scoped_refptr<TableInfo>& indexed_table,
      uint32_t current_version, const LeaderEpoch& epoch);

  // Clears the fully_applied_* state for the given table and optionally sets it to RUNNING.
  // If the version has changed and does not match the expected version no
  // change is made.
  static Status ClearFullyAppliedAndUpdateState(
      CatalogManager* mgr, const scoped_refptr<TableInfo>& table,
      std::optional<uint32_t> expected_version, bool update_state_to_running,
      const LeaderEpoch& epoch);

  // Copies the current schema, schema_version, indexes and index_info
  // into their fully_applied_* equivalents. This is useful to ensure
  // that the master returns the fully applied version of the table schema
  // while the next alter table is in progress.
  static void CopySchemaDetailsToFullyApplied(SysTablesEntryPB* state);

  // Updates and persists the IndexPermission corresponding to the index_table_id for
  // the indexed_table's TableInfo.
  // Returns whether any permissions were actually updated (leading to a version being incremented).
  static Result<bool> UpdateIndexPermission(
      CatalogManager* mgr, const scoped_refptr<TableInfo>& indexed_table,
      const std::unordered_map<TableId, IndexPermissions>& perm_mapping, const LeaderEpoch& epoch,
      std::optional<uint32_t> current_version = std::nullopt);

 private:
  // What ClassifyIndexes found in the indexed table, bucketed by the transition each index is
  // eligible for.  It records no decisions: which buckets become work is up to the entry point.
  struct IndexClassification {
    // YCQL indexes at any permission other than READ_WRITE_AND_DELETE, DO_BACKFILL, and
    // INDEX_UNUSED, with the permission each moves to next.  The master drives these transitions
    // on its own.
    std::unordered_map<TableId, IndexPermissions> ycql_permission_updates;
    // YSQL indexes below INDEX_PERM_DO_BACKFILL, with the permission each moves to next.  In
    // practice, that is WRITE_AND_DELETE moving to DO_BACKFILL, since YSQL indexes are created at
    // WRITE_AND_DELETE.  Postgres drives these transitions, so they become work only when postgres
    // asks through CatalogManager::BackfillIndex.
    std::unordered_map<TableId, IndexPermissions> ysql_permission_updates;
    // Indexes at INDEX_PERM_DO_BACKFILL, in table order.  deferrable marks the ones an entry point
    // that honors backfill deferrals holds back for a later trigger.
    struct ReadyIndex {
      IndexInfoPB info;
      bool deferrable;
    };
    std::vector<ReadyIndex> ready_to_backfill;
    // YCQL indexes at INDEX_PERM_INDEX_UNUSED.  A YSQL index at that permission is ignored with a
    // warning, see ClassifyIndexes.
    std::vector<IndexInfoPB> indexes_to_delete;
    // The indexes of the table's recorded backfill job when no backfill is running: the job was
    // lost, most likely to a master failover, and must restart with exactly that set.
    std::optional<std::vector<IndexInfoPB>> lost_backfill;
    // Whether the table already has a backfill running.  Read before the indexed table's read lock
    // is taken.  It only decides whether ApplyIndexStateMachineActions treats a nonempty backfill
    // list as work to launch, and StartBackfillingData re-checks it in SetIsBackfilling.
    bool is_backfilling = false;
    bool is_ysql_table = false;
  };

  // The one decision an entry point makes from a classification: which ready indexes to back fill
  // now, and which to hold back as riders that launch only alongside them.
  struct BackfillChoice {
    std::vector<IndexInfoPB> indexes_to_backfill;
    std::vector<IndexInfoPB> deferred_indexes;
  };

  // Examine the indexed table under its read lock and bucket its indexes.  Returns nullopt if the
  // table's version differs from current_version, meaning another thread already launched the
  // next version.
  static std::optional<IndexClassification> ClassifyIndexes(
      const scoped_refptr<TableInfo>& indexed_table, uint32_t current_version);

  // Act on a classification and the entry point's backfill choice, for the two entry points that
  // carry backfill work.  Restarts a lost backfill in place of whatever the entry point chose,
  // truncates the list when batching is off, clears the fully applied state when there is nothing
  // to do, and otherwise hands the work to the per-table-type step below.
  static Status ApplyIndexStateMachineActions(
      CatalogManager* catalog_manager, const scoped_refptr<TableInfo>& indexed_table,
      const IndexClassification& classification, BackfillChoice choice, uint32_t current_version,
      const LeaderEpoch& epoch);

  // The YSQL step, reached only from the schema version report: start backfilling the ready
  // indexes.  Postgres drives YSQL permissions, so the report carries no permission update, and the
  // master deletes and defers only YCQL indexes.
  static Status LaunchYsqlBackfill(
      CatalogManager* catalog_manager, const scoped_refptr<TableInfo>& indexed_table,
      const IndexClassification& classification, BackfillChoice choice, uint32_t current_version,
      const LeaderEpoch& epoch);

  // The master drives YCQL index permissions itself: persist the next permission for every index
  // that has one and alert tservers, delete an index that reached INDEX_PERM_INDEX_UNUSED, or start
  // backfilling the ready indexes together with any deferred ones being released.
  static Status ApplyYcqlActions(
      CatalogManager* catalog_manager, const scoped_refptr<TableInfo>& indexed_table,
      const IndexClassification& classification, BackfillChoice choice, uint32_t current_version,
      const LeaderEpoch& epoch);

  // Start Index Backfill process/step for the specified table/index.  If requester_transaction is
  // provided, it will be used to monitor the liveness of the PG backend that initiated the
  // backfill.
  static Status StartBackfillingData(
      CatalogManager* catalog_manager, const scoped_refptr<TableInfo>& indexed_table,
      const std::vector<IndexInfoPB>& idx_infos, std::optional<uint32_t> expected_version,
      const LeaderEpoch& epoch,
      std::optional<TransactionMetadata> requester_transaction);
};

class BackfillTablet;
class BackfillChunk;
class BackfillTableJob;

// This class is responsible for backfilling the specified indexes on the
// indexed_table.
class BackfillTable : public std::enable_shared_from_this<BackfillTable> {
 public:
  BackfillTable(Master *master, ThreadPool *callback_pool,
                const scoped_refptr<TableInfo> &indexed_table,
                std::vector<IndexInfoPB> indexes,
                const scoped_refptr<NamespaceInfo> &ns_info,
                LeaderEpoch epoch,
                std::optional<TransactionMetadata> requester_transaction);

  Status Launch();

  Status UpdateSafeTime(const Status& s, HybridTime ht) EXCLUDES(mutex_);

  Status Done(const Status& s, const std::unordered_set<TableId>& failed_indexes);

  Master* master() { return master_; }

  ThreadPool* threadpool() { return callback_pool_; }

  const std::string& requested_index_names() const { return requested_index_names_; }

  int32_t schema_version() const { return schema_version_; }

  std::string LogPrefix() const;

  std::string description() const;

  enum class State : uint8_t {
    kRunning,
    kSuccess,
    kFailed,
  };

  State state() const {
    return state_.load(std::memory_order_acquire);
  }

  bool done() const {
    return state() != State::kRunning;
  }

  bool timestamp_chosen() const {
    return timestamp_chosen_.load(std::memory_order_acquire);
  }

  HybridTime read_time_for_backfill() const EXCLUDES(mutex_) {
    std::lock_guard l(mutex_);
    return read_time_for_backfill_;
  }

  const std::string GetNamespaceName() const;

  const std::vector<IndexInfoPB>& index_infos() const { return index_infos_; }

  // Immutable per-job uniqueness-check mode; set in the constructor (persisted value for a
  // resumed job, freshly selected for a new one) and persisted by Launch().
  UniqueIndexBackfillMode unique_index_backfill_mode() const {
    return unique_index_backfill_mode_;
  }

  // True when the deferred verification outcome decides publication for this job
  // (fail-closed flag + SKIP_ALL + PGSQL); false means observational (shadow) semantics.
  // Latched and persisted like unique_index_backfill_mode(): runtime flag flips cannot
  // reinterpret an active job.
  bool verification_gates_publication() const {
    return verification_gates_publication_;
  }

  // Per-job secret for keyed violation fingerprints; latched and persisted like the mode.
  // In-process use only (verification requests): it must never reach logs or RPC responses.
  const std::string& verification_fingerprint_key() const {
    return verification_fingerprint_key_;
  }

  const std::unordered_set<TableId> indexes_to_build() const;

  const TableId& indexed_table_id() const { return indexed_table_->id(); }

  scoped_refptr<TableInfo> table() { return indexed_table_; }

  Status UpdateRowsProcessedForIndexTable(
      const uint64_t num_rows_read_from_table_for_backfill,
      const std::unordered_map<TableId, double>& num_rows_backfilled_in_index);

  const LeaderEpoch& epoch() const { return epoch_; }

  bool using_table_locks() const { return using_table_locks_.load(std::memory_order_acquire); }

  const ash::WaitStateInfoPtr& wait_state() const { return wait_state_; }

  static bool GetIndexTableRetainsDeleteMarkers(const PersistentTableInfo& index_table);

  static void UnsetIndexTableRetainsDeleteMarkers(PersistentTableInfo* index_table);

  Status Abort(bool from_liveness = false);

  // Join point for waited ordering-generation activation: called exactly once per
  // UpdateOrderingGenerationForTablet, including aborted ones (an abort is a failure here). Any
  // failure aborts the job; the last callback re-enables index-table splitting and launches the
  // backfill chunks, or, if the terminal funnel ran meanwhile, launches the deferred release.
  void OrderingGenerationUpdateDone(const Status& status, const TabletId& tablet_id);

  // Join point for the waited release: called exactly once per UpdateOrderingGenerationForTablet.
  // A tablet the master no longer lists for its index (deleted with the index, or a retired
  // split parent) counts as released; any other failure -- including an abort, which here means
  // a table teardown or a leadership change the epoch check in the retry path recognizes --
  // re-launches the release for that tablet after a delay, without bound: the persisted job owns
  // the release until every tablet acknowledges it. The last acknowledgement of a round starts
  // the next one; the funnel finishes (FinishIndexPermissionUpdate) once a round finds no live
  // tablet left to release.
  void OrderingGenerationReleaseDone(
      const Status& status, const TabletId& tablet_id, const TableId& index_table_id);

  // Join point for shadow verification: called by VerifyUniqueIndexForTablet once per
  // completed RPC (a paginated tablet may complete through several calls).
  void ShadowVerificationTabletDone(
      const TabletInfoPtr& tablet, const Status& status,
      const tserver::VerifyUniqueIndexTabletResponsePB& resp) EXCLUDES(mutex_);

 private:
  void LaunchBackfillOrAbort();
  Status WaitForTabletSplitting();
  Status DoLaunchBackfill();
  Status LaunchComputeSafeTimeForRead() EXCLUDES(mutex_);
  Status DoBackfill();

  // Resolves the unique-index tables of this job (activation/release targets). Missing tables
  // (concurrent DROP INDEX) are skipped, matching AllowCompactionsToGCDeleteMarkers.
  Result<std::vector<scoped_refptr<TableInfo>>> GetUniqueIndexTables(
      RestrictToIndexesToBuild restrict_to_indexes_to_build) const;

  // Fences splitting of `table` in the tablet-split manager and waits for in-flight splits to
  // finish, so the tablet set is stable for whatever the caller does next (and the tablet-side
  // pending-split rejection of CHANGE_METADATA_OP is not exercised). Bounded by
  // index_backfill_tablet_split_completion_timeout_sec. The caller re-enables splitting.
  Status DisableAndDrainSplitting(const TableInfo& table, const char* purpose);

  // Fails unless this master still holds the leader epoch the job was launched in. Asynchronous
  // continuations (release retries) stop on a stale epoch: the persisted job is re-driven by the
  // new leader, and sys-catalog writes under the old epoch would be refused anyway.
  Status CheckLeaderEpoch() const;

  // SKIP_ALL only: fences and drains index-table splitting, then fans out waited activation
  // tasks over every tablet of every unique index in the job. The job continues into
  // LaunchBackfillTablets through OrderingGenerationUpdateDone. Skipped once the terminal
  // funnel has requested the release, so no activation can land after it.
  Status LaunchOrderingGenerationActivation();

  // Launches the per-tablet backfill chunk drivers (the tail of the pre-activation DoBackfill).
  Status LaunchBackfillTablets();

  // SKIP_ALL only: one release round -- fans out waited release tasks over every live tablet of
  // every unique index in the job (built or not: activation may have partially succeeded) that
  // has not acknowledged yet, and finishes the funnel when none is left. Rounds repeat until the
  // live set is covered, so split children created during the release are reached too. Runs in
  // the terminal funnel after the permission update and before the job is cleared, so a master
  // that dies mid-release leaves a persisted job for the next leader to re-drive.
  Status LaunchOrderingGenerationRelease();
  // Re-sends the release to one tablet whose previous attempt failed (scheduled by
  // OrderingGenerationReleaseDone only, so each failing tablet has exactly one retry chain).
  Status RelaunchOrderingGenerationRelease(
      const TabletId& tablet_id, const TableId& index_table_id);
  void ScheduleOrderingGenerationReleaseRetry(
      const TabletId& tablet_id, const TableId& index_table_id);
  // Whether the master no longer lists `tablet_id` as a live tablet of its index: deleted with
  // the index, or retired by a split. Decided from the catalog only -- a tserver NotFound means
  // "not on this server", which a leader move explains.
  bool IndexTabletGone(const TabletId& tablet_id, const TableId& index_table_id) const;

  // The tail of the terminal funnel: clears the persisted job and the in-memory backfilling
  // state, re-enables splitting, and sends the indexed table's alter request.
  Status FinishIndexPermissionUpdate();

  // Observational (never publication-gating) verification phase, run after a successful
  // SKIP_ALL backfill while the ordering generation is still active, and gated behind
  // FLAGS_ysql_index_backfill_shadow_verification. The job has exactly one index (YSQL never
  // batches), so the phase verifies that index over its tablets with bounded concurrency,
  // short-circuits on the first non-clean outcome, persists durable progress in
  // BackfillJobPB.unique_index_verification, and always continues into
  // UpdateIndexPermissionsForIndexes.
  Status LaunchShadowVerificationOrFinish() EXCLUDES(mutex_);
  Status StartShadowVerification(const scoped_refptr<TableInfo>& index_table) EXCLUDES(mutex_);
  Status LaunchShadowVerificationTablet(
      const TabletInfoPtr& tablet, const std::string& start_key) EXCLUDES(mutex_);
  Status RecordShadowVerificationOutcome(
      UniqueIndexVerificationStatePB::State state, const std::string& reason,
      const std::string& violation_fingerprint = std::string()) EXCLUDES(mutex_);
  // Gating mode: marks the job's unique index per the verification outcome -- SUCCESS for
  // VERIFY_CLEAN, FAILED (with a value-free reason; VIOLATION carries the unique-violation
  // code) otherwise. Filtered through indexes_to_build(), so an index already marked (a resume
  // after a crash past the marking) is not marked again: MarkIndexesAsSuccess checkpoints the
  // index with xCluster, which must happen once.
  Status ApplyVerificationOutcomeMarking(
      UniqueIndexVerificationStatePB::State state, const std::string& reason);
  Status FinishShadowVerification();
  // The job's persisted verification state (VERIFY_NONE when never started).
  Result<UniqueIndexVerificationStatePB> PersistedVerificationState() const;
  static bool IsTerminalVerificationState(UniqueIndexVerificationStatePB::State state);

  // Coordinator failure: the phase is on the CREATE INDEX critical path and must never
  // strand it, so this always continues into publication. Observational mode degrades the
  // in-flight index to VERIFY_INCONCLUSIVE and publishes; gating mode additionally fails
  // every unique index still unverified (in-flight, never reached, or never selected).
  void ShadowVerificationPhaseFailed(const Status& status, const char* while_doing)
      EXCLUDES(mutex_);

  // Reads (or initializes and persists) the job's verification state, applying `mutator`
  // under the indexed table's write lock.
  Status MutateVerificationState(
      const std::function<void(UniqueIndexVerificationStatePB*)>& mutator);

  Status MarkAllIndexesAsFailed();
  Status MarkAllIndexesAsSuccess();
  Status MarkIndexesAsSuccess(const std::unordered_set<TableId>& index_ids);

  // Whether the job's single index is unique (the only kind deferred verification applies to).
  bool JobIndexIsUnique() const;

  Status MarkIndexesAsFailed(
      const std::unordered_set<TableId>& indexes, const Status& backfill_status);
  Status MarkIndexesAsDesired(
      const std::unordered_set<TableId>& index_ids, BackfillJobPB_State state,
      const Status& backfill_status);

  Status AlterTableStateToAbort();
  Status AlterTableStateToSuccess();

  void StartRequesterLivenessMonitor();
  void StopLivenessMonitor();
  Status CheckIfDone();
  Status UpdateIndexPermissionsForIndexes();
  Status ClearCheckpointStateInTablets();
  Status SetSafeTimeAndStartBackfill(const HybridTime& read_time) EXCLUDES(mutex_);

  // Persist the value in read_time_for_backfill_ to the sys-catalog and start the backfill job.
  Status PersistSafeTimeAndStartBackfill() EXCLUDES(mutex_);

  // For the xCluster replicated backfill path, the source runs the backfill and replicates the
  // writes, so there is no local backfill and we can just mark the backfill as done.
  Status FinalizeReplicatedIndexBackfill(HybridTime source_backfill_ht);

  // We want to prevent major compactions from garbage collecting delete markers
  // on an index table, until the backfill process is complete.
  // This API is used at the end of a successful backfill to enable major compactions
  // to gc delete markers on an index table.
  Status AllowCompactionsToGCDeleteMarkers(const TableId& index_table_id);

  // Send the "backfill done request" to all tablets of the specified table.
  Status SendRpcToAllowCompactionsToGCDeleteMarkers(
      const TableInfoPtr& index_table);
  // Send the "backfill done request" to the specified tablet.
  Status SendRpcToAllowCompactionsToGCDeleteMarkers(
      const TabletInfoPtr& index_table_tablet, const std::string& table_id);

  Master* master_;
  ThreadPool* callback_pool_;
  const scoped_refptr<TableInfo> indexed_table_;
  const std::vector<IndexInfoPB> index_infos_;
  int32_t schema_version_;
  UniqueIndexBackfillMode unique_index_backfill_mode_ =
      UniqueIndexBackfillMode::UNIQUE_INDEX_BACKFILL_CHECK_ALL;
  bool verification_gates_publication_ = false;
  std::string verification_fingerprint_key_;

  std::atomic<State> state_{State::kRunning};
  std::atomic_bool timestamp_chosen_{false};
  std::atomic<size_t> tablets_pending_;
  std::atomic<size_t> num_tablets_;
  std::atomic_bool ordering_generation_activated_{false};
  // Ordering-generation fan-out bookkeeping (SKIP_ALL). The activation and release joins run on
  // task callback threads concurrently with the terminal funnel, so the counters and the
  // hand-off flags are guarded together: the funnel requests the release under the lock, and
  // either sees no activation in flight (launches it) or leaves it to the last activation
  // callback; activation fan-out checks the request under the same lock, so no activation can
  // start after the release was requested.
  mutable std::mutex generation_mutex_;
  size_t activation_tablets_pending_ GUARDED_BY(generation_mutex_) = 0;
  bool release_requested_ GUARDED_BY(generation_mutex_) = false;
  bool release_launched_ GUARDED_BY(generation_mutex_) = false;
  size_t release_tablets_pending_ GUARDED_BY(generation_mutex_) = 0;
  std::unordered_set<TabletId> release_acked_tablets_ GUARDED_BY(generation_mutex_);
  // Outcome of the permission update, carried across the asynchronous release wait into
  // FinishIndexPermissionUpdate (for the monitored task's terminal state and the final log).
  std::atomic_bool funnel_all_success_{false};

  // Shadow verification progress; guarded by mutex_.
  struct ShadowVerificationState {
    scoped_refptr<TableInfo> index_table;  // The job's unique index; null before the phase.
    HybridTime verify_upper_ht;
    std::deque<TabletInfoPtr> pending_tablets;
    size_t in_flight = 0;
    bool terminal = false;  // The phase reached an outcome; late responses are ignored.
    // Scan accounting for the job's verification phase, aggregated from per-tablet responses
    // and logged with the recorded outcome. Resets when the phase (re)starts.
    uint64_t dockey_groups_scanned = 0;
    uint64_t versions_scanned = 0;
    uint64_t fallback_groups = 0;
  };
  ShadowVerificationState shadow_verification_ GUARDED_BY(mutex_);
  std::atomic_bool shadow_verification_finished_{false};
  std::atomic_bool using_table_locks_{false};
  std::shared_ptr<BackfillTableJob> backfill_job_;
  mutable simple_spinlock mutex_;
  HybridTime read_time_for_backfill_ GUARDED_BY(mutex_){HybridTime::kMin};
  const std::unordered_set<TableId> requested_index_ids_;
  const std::string requested_index_names_;

  const scoped_refptr<NamespaceInfo> ns_info_;
  LeaderEpoch epoch_;
  ash::WaitStateInfoPtr wait_state_;
  std::optional<TransactionMetadata> requester_transaction_;
  std::weak_ptr<DdlRequesterLivenessTask> liveness_task_ GUARDED_BY(mutex_);
};


class BackfillTableJob : public server::MonitoredTask {
 public:
  explicit BackfillTableJob(std::shared_ptr<BackfillTable> backfill_table)
      : backfill_table_(backfill_table),
        requested_index_names_(backfill_table_->requested_index_names()) {}

  server::MonitoredTaskType type() const override {
    return server::MonitoredTaskType::kBackfillTable;
  }

  std::string type_name() const override { return "Backfill Table"; }

  std::string description() const override;

  void SetState(server::MonitoredTaskState new_state);

  server::MonitoredTaskState AbortAndReturnPrevState(
      const Status& status, bool call_task_finisher) override;

  void MarkDone();

 private:
  std::shared_ptr<BackfillTable> backfill_table_;
  const std::string requested_index_names_;
};

// A background task which is responsible for backfilling rows from a given
// tablet in the indexed table.
class BackfillTablet : public std::enable_shared_from_this<BackfillTablet> {
 public:
  BackfillTablet(
      std::shared_ptr<BackfillTable> backfill_table, TabletInfoPtr&& tablet);

  Status Launch() { return LaunchNextChunkOrDone(); }

  Status LaunchNextChunkOrDone();
  Status Done(
      const Status& status,
      const std::optional<std::string>& backfilled_until,
      const uint64_t num_rows_read_from_table_for_backfill,
      const std::unordered_map<TableId, double>& num_rows_backfilled_in_index,
      const std::unordered_set<TableId>& failed_indexes);

  Master* master() { return backfill_table_->master(); }

  ThreadPool* threadpool() { return backfill_table_->threadpool(); }

  HybridTime read_time_for_backfill() {
    return backfill_table_->read_time_for_backfill();
  }

  const std::unordered_set<TableId> indexes_to_build() {
    return backfill_table_->indexes_to_build();
  }
  const TableId& indexed_table_id() { return backfill_table_->indexed_table_id(); }
  const std::vector<IndexInfoPB>& index_infos() const { return backfill_table_->index_infos(); }

  UniqueIndexBackfillMode unique_index_backfill_mode() const {
    return backfill_table_->unique_index_backfill_mode();
  }

  const std::string& requested_index_names() { return backfill_table_->requested_index_names(); }

  int32_t schema_version() { return backfill_table_->schema_version(); }

  const TabletInfoPtr& tablet() { return tablet_; }

  bool done() const {
    return done_.load(std::memory_order_acquire);
  }

  std::string LogPrefix() const;

  const std::string GetNamespaceName() const { return backfill_table_->GetNamespaceName(); }

  const ash::WaitStateInfoPtr& wait_state() const {
    return backfill_table_->wait_state();
  }

 private:
  Status UpdateBackfilledUntil(
      const std::string& backfilled_until, const uint64_t num_rows_read_from_table_for_backfill,
      const std::unordered_map<TableId, double>& num_rows_backfilled_in_index);

  std::shared_ptr<BackfillTable> backfill_table_;
  const TabletInfoPtr tablet_;
  dockv::Partition partition_;

  // if non-empty, corresponds to the row in the tablet up to which
  // backfill has been already processed (non-inclusive). The next
  // request to backfill has to start backfilling from this row till
  // the end of the tablet range.
  std::string backfilled_until_;
  std::atomic_bool done_{false};
};

// Fetches a safe read time (>= min_cutoff) from one tablet's leader. No write can commit on the
// tablet at or below the returned time once it is returned, so the max over all tablets is a
// correct backfill read time.
class GetSafeTimeForTablet : public RetryingTSRpcTaskWithTable {
 public:
  // Invoked once with the safe time or the error, except when the task is aborted.
  using SafeTimeCallback = std::function<void(const Status&, HybridTime)>;

  GetSafeTimeForTablet(
      Master* master,
      ThreadPool* callback_pool,
      const TabletInfoPtr& tablet,
      HybridTime min_cutoff,
      LeaderEpoch epoch,
      ash::WaitStateInfoPtr wait_state,
      bool only_abort_txns_not_using_table_locks,
      std::string description_detail,
      SafeTimeCallback callback)
      : RetryingTSRpcTaskWithTable(
            master, callback_pool,
            std::unique_ptr<TSPicker>(new PickLeaderReplica(tablet)), tablet->table(),
            std::move(epoch),
            /* async_task_throttler */ nullptr),
        tablet_(tablet),
        min_cutoff_(min_cutoff),
        wait_state_(std::move(wait_state)),
        only_abort_txns_not_using_table_locks_(only_abort_txns_not_using_table_locks),
        description_detail_(std::move(description_detail)),
        callback_(std::move(callback)) {
    // No deadline for the task, refer to ComputeDeadline() for a single attempt deadline.
    deadline_ = MonoTime::Max();
  }

  Status Launch();

  server::MonitoredTaskType type() const override {
    return server::MonitoredTaskType::kGetSafeTime;
  }

  std::string type_name() const override { return "Get SafeTime for Tablet"; }

  std::string description() const override {
    return yb::Format("GetSafeTime for $0 $1", tablet_id(), description_detail_);
  }

 private:
  TabletId tablet_id() const override { return tablet_->id(); }

  void HandleResponse(int attempt) override;

  bool SendRequest(int attempt) override;

  void UnregisterAsyncTaskCallback() override;

  tserver::GetSafeTimeResponsePB resp_;
  const TabletInfoPtr tablet_;
  const HybridTime min_cutoff_;
  const ash::WaitStateInfoPtr wait_state_;
  const bool only_abort_txns_not_using_table_locks_;
  const std::string description_detail_;
  const SafeTimeCallback callback_;
};

// Activates or releases the index-backfill write-ID ordering generation on one index tablet
// via the UpdateIndexBackfillOrderingGeneration admin RPC (a Raft-replicated
// ChangeMetadataOperation on the tablet). Activation is waited: notify_backfill_table joins
// back into BackfillTable::OrderingGenerationUpdateDone so the job proceeds only once every
// index tablet acked, and fails otherwise. Release is fire-and-forget (idempotent,
// self-healing backstops converge stragglers).
class UpdateOrderingGenerationForTablet : public RetryingTSRpcTaskWithTable {
 public:
  UpdateOrderingGenerationForTablet(
      std::shared_ptr<BackfillTable> backfill_table,
      const TabletInfoPtr& tablet,
      const TableId& index_table_id,
      tablet::ActivateGeneration activate,
      NotifyBackfillTable notify_backfill_table,
      LeaderEpoch epoch);

  Status Launch();

  server::MonitoredTaskType type() const override {
    return server::MonitoredTaskType::kUpdateIndexBackfillOrderingGeneration;
  }

  std::string type_name() const override { return "Update index-backfill ordering generation"; }

  std::string description() const override;

 private:
  TabletId tablet_id() const override;

  void HandleResponse(int attempt) override;

  bool SendRequest(int attempt) override;

  void UnregisterAsyncTaskCallback() override;

  tserver::ChangeMetadataResponsePB resp_;
  const std::shared_ptr<BackfillTable> backfill_table_;
  const TabletInfoPtr tablet_;
  const TableId index_table_id_;
  const tablet::ActivateGeneration activate_;
  const NotifyBackfillTable notify_backfill_table_;
};

// Runs one deferred-uniqueness-verification RPC against one index tablet on behalf of the
// shadow verification phase; completion (including per-page completion when the tablet is
// paginated) joins back into BackfillTable::ShadowVerificationTabletDone.
class VerifyUniqueIndexForTablet : public RetryingTSRpcTaskWithTable {
 public:
  VerifyUniqueIndexForTablet(
      std::shared_ptr<BackfillTable> backfill_table,
      const TabletInfoPtr& tablet,
      const TableId& index_table_id,
      HybridTime backfill_read_ht,
      HybridTime verify_upper_ht,
      std::string start_key,
      LeaderEpoch epoch);

  Status Launch();

  server::MonitoredTaskType type() const override {
    return server::MonitoredTaskType::kVerifyUniqueIndexTablet;
  }

  std::string type_name() const override { return "Verify unique index tablet"; }

  std::string description() const override;

  MonoTime ComputeDeadline() const override;

 private:
  TabletId tablet_id() const override;

  void HandleResponse(int attempt) override;

  bool SendRequest(int attempt) override;

  void UnregisterAsyncTaskCallback() override;

  tserver::VerifyUniqueIndexTabletResponsePB resp_;
  const std::shared_ptr<BackfillTable> backfill_table_;
  const TabletInfoPtr tablet_;
  const TableId index_table_id_;
  const HybridTime backfill_read_ht_;
  const HybridTime verify_upper_ht_;
  const std::string start_key_;
};

// A background task which is responsible for backfilling rows in the partitions
// [start, end) on the indexed table.
class BackfillChunk : public RetryingTSRpcTaskWithTable {
 public:
  BackfillChunk(std::shared_ptr<BackfillTablet> backfill_tablet,
                const std::string& start_key,
                LeaderEpoch epoch);

  Status Launch();

  server::MonitoredTaskType type() const override {
    return server::MonitoredTaskType::kBackfillTabletChunk;
  }

  std::string type_name() const override { return "Backfill Index Table"; }

  std::string description() const override;

  MonoTime ComputeDeadline() const override;

 private:
  TabletId tablet_id() const override { return backfill_tablet_->tablet()->id(); }

  void HandleResponse(int attempt) override;

  bool SendRequest(int attempt) override;

  void UnregisterAsyncTaskCallback() override;

  int num_max_retries() override;
  int max_delay_ms() override;

  TableType GetTableType() const {
    return backfill_tablet_->tablet()->table()->GetTableType();
  }

  const std::unordered_set<TableId> indexes_being_backfilled_;
  std::unordered_map<TableId, double> num_rows_backfilled_in_index_;
  tserver::BackfillIndexResponsePB resp_;
  std::shared_ptr<BackfillTablet> backfill_tablet_;
  std::string start_key_;
  const std::string requested_index_names_;
};

}  // namespace master
}  // namespace yb
