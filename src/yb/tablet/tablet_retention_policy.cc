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

#include "yb/tablet/tablet_retention_policy.h"

#include <iosfwd>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "yb/common/common_fwd.h"
#include "yb/common/schema.h"
#include "yb/common/snapshot.h"
#include "yb/common/transaction_error.h"

#include "yb/dockv/doc_ttl_util.h"

#include "yb/gutil/ref_counted.h"

#include "yb/rocksdb/options.h"
#include "yb/rocksdb/types.h"

#include "yb/server/hybrid_clock.h"

#include "yb/tablet/abstract_tablet.h"
#include "yb/tablet/tablet_fwd.h"
#include "yb/tablet/tablet_metadata.h"

#include "yb/util/enums.h"
#include "yb/util/logging.h"
#include "yb/util/strongly_typed_bool.h"
#include "yb/util/flag_validators.h"
#include "yb/util/flags.h"

using namespace std::literals;

DEFINE_UNKNOWN_int32(timestamp_syscatalog_history_retention_interval_sec, 4 * 3600,
    "The time interval in seconds to retain syscatalog history for CDC to read specific schema "
    "version. Point-in-time reads at a hybrid time further than this in the past might not be "
    "allowed after a compaction. Set this to be higher than the expected maximum duration of any "
    "single transaction in your application.");

DEFINE_UNKNOWN_bool(enable_history_cutoff_propagation, false,
            "Should we use history cutoff propagation (true) or calculate it locally (false).");

DEFINE_UNKNOWN_int32(history_cutoff_propagation_interval_ms, 180000,
             "History cutoff propagation interval in milliseconds.");

DEFINE_NON_RUNTIME_uint32(history_retention_reader_shards, 0,
    "Number of shards that the active read times of a tablet are split into, read when the tablet "
    "is opened. A read registers in the shard of its CPU, so more shards mean less contention "
    "between concurrent reads of a tablet, but more memory per tablet and slower history cutoff "
    "computations, which lock all shards. Zero picks an eighth of the CPUs, at least 1 and at "
    "most 64.");
DEFINE_validator(history_retention_reader_shards, FLAG_RANGE_VALIDATOR(0, 64));
TAG_FLAG(history_retention_reader_shards, advanced);

DEFINE_test_flag(uint64, committed_history_cutoff_initial_value_usec, 0,
                 "Initial value for committed_history_cutoff_");

DECLARE_int32(timestamp_history_retention_interval_sec);

namespace yb {
namespace tablet {

using docdb::HistoryCutoff;
using docdb::HistoryRetentionDirective;

namespace {

HybridTime ClockBasedHistoryCutoff(server::Clock* clock) {
  return clock->Now().AddSeconds(
      -ANNOTATE_UNPROTECTED_READ(FLAGS_timestamp_history_retention_interval_sec));
}

}

TabletRetentionPolicy::TabletRetentionPolicy(
    server::ClockPtr clock, const AllowedHistoryCutoffProvider& allowed_history_cutoff_provider,
    RaftGroupMetadata* metadata,
    const IsTransactionalXClusterTargetProvider& is_transactional_xcluster_target_provider)
    : clock_(std::move(clock)), allowed_history_cutoff_provider_(allowed_history_cutoff_provider),
      is_transactional_xcluster_target_provider_(is_transactional_xcluster_target_provider),
      metadata_(*metadata), is_sys_catalog_(metadata->IsSysCatalog()),
      log_prefix_(metadata->LogPrefix()),
      apply_history_cutoff_floor_(!metadata->IsSysCatalog()),
      reader_shards_(NumCpuShards(FLAGS_history_retention_reader_shards)) {
    if (PREDICT_FALSE(FLAGS_TEST_committed_history_cutoff_initial_value_usec > 0)) {
      committed_history_cutoff_information_.primary_cutoff_ht = HybridTime::FromMicros(
          FLAGS_TEST_committed_history_cutoff_initial_value_usec);
      LOG(INFO) << "Initial value of committed_history_cutoff_ is "
                << committed_history_cutoff_information_;
      absl::MutexLock lock(&mutex_);
      PublishEarliestAllowedReadHt();
    }
}

HistoryCutoff TabletRetentionPolicy::UpdateCommittedHistoryCutoff(HistoryCutoff value) {
  absl::MutexLock lock(&mutex_);
  VLOG_WITH_PREFIX(4) << __func__ << "(" << value << ")";
  committed_history_cutoff_information_.MakeAtLeast(value);
  PublishEarliestAllowedReadHt();
  return committed_history_cutoff_information_;
}

void TabletRetentionPolicy::SeedHistoryCutoffFromFlushedFrontier(HistoryCutoff value) {
  absl::MutexLock lock(&mutex_);
  VLOG_WITH_PREFIX(4) << __func__ << "(" << value << ")";
  used_history_cutoff_floor_.MakeAtLeast(value.primary_cutoff_ht);
  committed_history_cutoff_information_.MakeAtLeast(value);
  PublishEarliestAllowedReadHt();
}

HistoryRetentionDirective TabletRetentionPolicy::GetRetentionDirective() {
  docdb::HistoryCutoff history_cutoff;
  {
    absl::MutexLock lock(&mutex_);
    const auto provided_allowed_cutoff = ProvidedAllowedCutoff();
    if (FLAGS_enable_history_cutoff_propagation) {
      // The result is not above the committed cutoff, and a reader that registers during the scan
      // passed the threshold published from that cutoff, so it is not below the result.
      history_cutoff = SanitizeHistoryCutoff(
          committed_history_cutoff_information_, provided_allowed_cutoff, GetActiveReaders());
      VLOG(4) << "Effective history cutoff due to propagation " << history_cutoff;
      ApplyUsedHistoryCutoffFloor(&history_cutoff);
    } else {
      // Held from the scan to the publish, so no reader registers below the new cutoff unseen.
      std::lock_guard shards_lock(reader_shards_);
      history_cutoff = EffectiveHistoryCutoff(provided_allowed_cutoff, GetActiveReadersUnlocked());
      VLOG(4) << "Effective history cutoff " << history_cutoff;
      ApplyUsedHistoryCutoffFloor(&history_cutoff);
      committed_history_cutoff_information_.MakeAtLeast(history_cutoff);
      PublishEarliestAllowedReadHtUnlocked();
    }
  }

  const bool is_transactional_xcluster_target =
      is_transactional_xcluster_target_provider_ &&
      is_transactional_xcluster_target_provider_(metadata_.namespace_id());

  return {
    .history_cutoff = history_cutoff,
    .table_ttl = dockv::TableTTL(*metadata_.schema()),
    .retain_delete_markers_in_major_compaction =
        docdb::ShouldRetainDeleteMarkersInMajorCompaction(
            ShouldRetainDeleteMarkersInMajorCompaction()),
    .is_transactional_xcluster_target = is_transactional_xcluster_target,
  };
}

HybridTime TabletRetentionPolicy::ProposedHistoryCutoff() {
  // For proposed history cutoff we don't respect active readers.
  absl::MutexLock lock(&mutex_);
  // TODO(Sanket): Since this is only for statistics collection, for the master there will be some
  // imprecision: only timestamp_syscatalog_history_retention_interval_sec is applied below, not
  // the PITR schedule, CDC SDK safe time and YSQL history retention pin terms of the master's
  // allowed-history-cutoff provider. Covered by #33033.

  // TODO: (Github issue #33033) ProposedHistoryCutoff is pure clock based and ignores the
  // allowed-history-cutoff provider, which triggers compaction frequently when snapshots
  // are being retained (by xCluster, PITR, long running DDLs, etc). Follow-up needed.
  auto cutoff = FLAGS_enable_history_cutoff_propagation
      ? committed_history_cutoff_information_.primary_cutoff_ht :
        ClockBasedHistoryCutoff(clock_.get());
  // The sys catalog tablet retains history for at least
  // timestamp_syscatalog_history_retention_interval_sec.
  if (is_sys_catalog_) {
    const auto syscatalog_retention_sec =
        ANNOTATE_UNPROTECTED_READ(FLAGS_timestamp_syscatalog_history_retention_interval_sec);
    if (syscatalog_retention_sec > 0) {
      cutoff.MakeAtMost(clock_->Now().AddSeconds(-syscatalog_retention_sec));
    }
  }
  return cutoff;
}

template <class CheckTooOld>
Result<TabletRetentionPolicy::ReaderShard::Iterator> TabletRetentionPolicy::ReaderShard::Register(
    HybridTime timestamp, const CheckTooOld& check_too_old) {
  absl::MutexLock lock(&mutex_);
  if (timestamp < earliest_allowed_read_ht_) {
    RETURN_NOT_OK(check_too_old(earliest_allowed_read_ht_));
  }
  return readers_.insert(timestamp);
}

Result<TabletRetentionPolicy::ReaderToken> TabletRetentionPolicy::RegisterReaderTimestamp(
    HybridTime timestamp) {
  const auto shard_idx = reader_shards_.CurrentShardIndex();
  auto it = VERIFY_RESULT(reader_shards_.shard(shard_idx).Register(
      timestamp, [this, timestamp](HybridTime earliest_read_time_allowed) -> Status {
    // When retain_delete_markers is true the tablet is an index table whose backfill is still in
    // progress.  Compaction then never drops delete markers, though it still garbage-collects
    // regular values overwritten at or below the history cutoff.  That suffices for the backfill
    // writes that read at the backfill safe time: a value visible at that time and not overwritten
    // since is the latest version at or below the cutoff and always survives, a value overwritten
    // since is regenerated by the backfill scan of its base row (so conflicts reappear as
    // backfill-vs-backfill checks), and the retained delete markers keep maintenance deletes
    // shadowing late-arriving backfill writes.  Skip the SnapshotTooOld check for such readers.
    // The justification above assumes the forward/backward uniqueness checks regenerate
    // conflicts from re-read base rows. A SKIP_ALL build (active index-backfill ordering
    // generation) removes those checks, so the bypass is unsound there -- and unnecessary:
    // the generation's retention barrier holds the cutoff below the verification window, so
    // legitimate readers in the window never reach this branch, and the verification scan
    // relies on this registration being a real check of the cutoff against its window.
    const bool bypass_allowed = ShouldRetainDeleteMarkersInMajorCompaction() &&
                                !metadata_.index_backfill_ordering_generation().active;
    if (!bypass_allowed) {
      return STATUS(
          SnapshotTooOld,
          Format(
              "Snapshot too old. Read point: $0, earliest read time allowed: $1, delta (usec): $2. "
              "Tablet: $3, Table: $4 ($5)",
              timestamp,
              earliest_read_time_allowed,
              earliest_read_time_allowed.PhysicalDiff(timestamp).ToPrettyString(),
              metadata_.raft_group_id(),
              metadata_.table_name(),
              metadata_.table_id()),
          TransactionError(TransactionErrorCode::kSnapshotTooOld));
    }
    VLOG_WITH_PREFIX(1) << "Allowing read at " << timestamp
                        << " despite history cutoff at " << earliest_read_time_allowed
                        << " because retain_delete_markers is set (index backfill in progress)";
    return Status::OK();
  }));
  return ReaderToken{.shard = shard_idx, .it = it};
}

void TabletRetentionPolicy::UnregisterReaderTimestamp(const ReaderToken& token) {
  reader_shards_.shard(token.shard).Unregister(token.it);
}

bool TabletRetentionPolicy::ShouldRetainDeleteMarkersInMajorCompaction() const {
  // If the index table is in the process of being backfilled, then we
  // want to retain delete markers until the backfill process is complete.
  return metadata_.schema()->table_properties().retain_delete_markers();
}

HybridTime TabletRetentionPolicy::GetEarliestAllowedReadHt() {
  // cotables_cutoff_ht is invalid (i.e kMin, kInvalid) when (1) any tablet other than the master
  // tablet or (2) the master tablet when there is no snapshot schedule in the cluster.
  // Check HistoryCutoff struct definition for more details.
  if (committed_history_cutoff_information_.cotables_cutoff_ht == HybridTime::kMin ||
      committed_history_cutoff_information_.cotables_cutoff_ht == HybridTime::kInvalid) {
    return committed_history_cutoff_information_.primary_cutoff_ht;
  }
  // cotables_cutoff_ht should only be set on the master tablet. It is used to determine the
  // retention for rows in pg catalog tables. Here we assume callers want to read pg catalog tables,
  // so we return cotables_cutoff_ht.
  // If callers are trying to read the syscatalog data (i.e. sys catalog entities in the sys.catalog
  // table used for YB metadata) then this is incorrect. However all logic that reads sys catalog
  // entities today reads from in memory state so this is currently safe.
  return committed_history_cutoff_information_.cotables_cutoff_ht;
}

HistoryCutoff TabletRetentionPolicy::HistoryCutoffToPropagate(HybridTime last_write_ht) {
  absl::MutexLock lock(&mutex_);

  auto now = CoarseMonoClock::now();

  VLOG_WITH_PREFIX_AND_FUNC(4)
      << ", last_write_ht: " << last_write_ht << ", left to wait: "
      << MonoDelta(next_history_cutoff_propagation_ - now);
  HybridTime earliest_ht = GetEarliestAllowedReadHt();
  if (disable_counter_ != 0 || !FLAGS_enable_history_cutoff_propagation ||
      now < next_history_cutoff_propagation_ || last_write_ht <= earliest_ht) {
    return { HybridTime(), HybridTime() };
  }

  next_history_cutoff_propagation_ =
      now + ANNOTATE_UNPROTECTED_READ(FLAGS_history_cutoff_propagation_interval_ms) * 1ms;

  // Only a proposal: a reader that registers after the scan is checked against the committed
  // cutoff, which changes when the proposal is applied.
  return EffectiveHistoryCutoff(ProvidedAllowedCutoff(), GetActiveReaders());
}

docdb::HistoryCutoff TabletRetentionPolicy::ProvidedAllowedCutoff() {
  if (!allowed_history_cutoff_provider_) {
    return {};
  }
  auto result = allowed_history_cutoff_provider_(&metadata_);
  LOG_WITH_PREFIX_AND_FUNC(DETAIL) << ", cutoff from the provider " << result;
  return result;
}

docdb::HistoryCutoff TabletRetentionPolicy::EffectiveHistoryCutoff(
    const docdb::HistoryCutoff& provided_allowed_cutoff, const ActiveReaders& readers) {
  auto clock_based_cutoff = ClockBasedHistoryCutoff(clock_.get());
  return SanitizeHistoryCutoff(
      { clock_based_cutoff, clock_based_cutoff }, provided_allowed_cutoff, readers);
}

HistoryCutoff TabletRetentionPolicy::SanitizeHistoryCutoff(
    HistoryCutoff proposed_cutoff, const docdb::HistoryCutoff& provided_allowed_cutoff,
    const ActiveReaders& readers) {
  docdb::HistoryCutoff allowed_cutoff = provided_allowed_cutoff;
  allowed_cutoff = ConstructMinCutoff(allowed_cutoff, proposed_cutoff);
  if (readers.earliest) {
    // There are readers restricting our garbage collection of old records.
    // Cannot garbage-collect any records that are still being read.
    allowed_cutoff = ConstructMinCutoff(allowed_cutoff, { readers.earliest, readers.earliest });
  }

  // If cotables_cutoff_ht from provider is invalid then keep it invalid.
  // This happens only on tservers, for the master both of them should be valid.
  if (!provided_allowed_cutoff.cotables_cutoff_ht) {
    allowed_cutoff.cotables_cutoff_ht = HybridTime::kInvalid;
  }

  VLOG_WITH_PREFIX(4) << __func__ << ", result: " << allowed_cutoff
                      << ", active readers: " << readers.count
                      << ", provided_allowed_cutoff: " << provided_allowed_cutoff
                      << ", schedules: " << AsString(metadata_.SnapshotSchedules());

  return allowed_cutoff;
}

void TabletRetentionPolicy::ApplyUsedHistoryCutoffFloor(HistoryCutoff* history_cutoff) {
  // Compacting below a cutoff already used is unsafe: a row's liveness entry can be at or below
  // the new cutoff while no version of some column is, and packing that row fails (#35445).
  // The floor never exceeds the committed cutoff, below which RegisterReaderTimestamp rejects
  // reads. It can override SanitizeHistoryCutoff's cap for index backfill readers, which are
  // accepted below the committed cutoff but don't depend on it.
  //
  // The sys catalog is exempt: it has no NOT NULL fixed-width value columns, and CDC reads
  // sys.catalog at past times without registering a reader (SysCatalogTable::GetTableSchema),
  // relying only on the provider's cdc_sdk_safe_time cap.
  if (!apply_history_cutoff_floor_) {
    return;
  }
  auto& cutoff = history_cutoff->primary_cutoff_ht;
  if (cutoff.is_valid() && used_history_cutoff_floor_.is_valid() &&
      cutoff < used_history_cutoff_floor_) {
    VLOG_WITH_PREFIX(1) << "Raising history cutoff " << cutoff << " to previously used "
                        << used_history_cutoff_floor_;
    cutoff = used_history_cutoff_floor_;
  }
  used_history_cutoff_floor_.MakeAtLeast(cutoff);
}

void TabletRetentionPolicy::ReaderShard::Unregister(Iterator it) {
  absl::MutexLock lock(&mutex_);
  readers_.erase(it);
}

void TabletRetentionPolicy::ReaderShard::AddTo(ActiveReaders& active_readers) const {
  absl::MutexLock lock(&mutex_);
  AddToUnlocked(active_readers);
}

void TabletRetentionPolicy::ReaderShard::AddToUnlocked(ActiveReaders& active_readers) const {
  mutex_.AssertHeld();
  if (readers_.empty()) {
    return;
  }
  active_readers.count += readers_.size();
  if (!active_readers.earliest || *readers_.begin() < active_readers.earliest) {
    active_readers.earliest = *readers_.begin();
  }
}

void TabletRetentionPolicy::ReaderShard::SetEarliestAllowedReadHt(HybridTime value) {
  absl::MutexLock lock(&mutex_);
  SetEarliestAllowedReadHtUnlocked(value);
}

void TabletRetentionPolicy::ReaderShard::SetEarliestAllowedReadHtUnlocked(HybridTime value) {
  mutex_.AssertHeld();
  earliest_allowed_read_ht_ = value;
}

TabletRetentionPolicy::ActiveReaders TabletRetentionPolicy::GetActiveReaders() {
  ActiveReaders result;
  reader_shards_.ForEach([&result](const ReaderShard& shard) {
    shard.AddTo(result);
  });
  return result;
}

TabletRetentionPolicy::ActiveReaders TabletRetentionPolicy::GetActiveReadersUnlocked() {
  ActiveReaders result;
  reader_shards_.ForEach([&result](const ReaderShard& shard) {
    shard.AddToUnlocked(result);
  });
  return result;
}

void TabletRetentionPolicy::PublishEarliestAllowedReadHt() {
  reader_shards_.ForEach([earliest = GetEarliestAllowedReadHt()](ReaderShard& shard) {
    shard.SetEarliestAllowedReadHt(earliest);
  });
}

void TabletRetentionPolicy::PublishEarliestAllowedReadHtUnlocked() {
  reader_shards_.ForEach([earliest = GetEarliestAllowedReadHt()](ReaderShard& shard) {
    shard.SetEarliestAllowedReadHtUnlocked(earliest);
  });
}

void TabletRetentionPolicy::EnableHistoryCutoffPropagation(bool value) {
  absl::MutexLock lock(&mutex_);
  if (value) {
    --disable_counter_;
  } else {
    ++disable_counter_;
  }
}

Result<ScopedReadOperation> ScopedReadOperation::Create(
    AbstractTablet* tablet,
    RequireLease require_lease,
    ReadHybridTime read_time) {
  if (!read_time) {
    read_time = ReadHybridTime::SingleTime(VERIFY_RESULT(tablet->SafeTime(require_lease)));
  }
  auto* policy = tablet->RetentionPolicy();
  if (!policy) {
    return ScopedReadOperation(nullptr, read_time, {});
  }
  return ScopedReadOperation(
      policy, read_time, VERIFY_RESULT(policy->RegisterReaderTimestamp(read_time.read)));
}

ScopedReadOperation::ScopedReadOperation(
    TabletRetentionPolicy* policy, const ReadHybridTime& read_time,
    const TabletRetentionPolicy::ReaderToken& reader_token)
    : policy_(policy), read_time_(read_time), reader_token_(reader_token) {
}

ScopedReadOperation::~ScopedReadOperation() {
  Reset();
}

ScopedReadOperation& ScopedReadOperation::operator=(ScopedReadOperation&& rhs) {
  Reset();
  policy_ = std::exchange(rhs.policy_, nullptr);
  read_time_ = rhs.read_time_;
  reader_token_ = rhs.reader_token_;
  return *this;
}

void ScopedReadOperation::Reset() {
  if (policy_) {
    policy_->UnregisterReaderTimestamp(reader_token_);
    policy_ = nullptr;
  }
}

}  // namespace tablet
}  // namespace yb
