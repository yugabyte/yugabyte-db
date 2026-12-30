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

#include <absl/synchronization/mutex.h>

#include <set>
#include <utility>

#include "yb/common/entity_ids_types.h"
#include "yb/common/read_hybrid_time.h"

#include "yb/docdb/docdb_compaction_context.h"

#include "yb/server/clock.h"

#include "yb/tablet/tablet_fwd.h"

#include "yb/util/cpu_sharded.h"

namespace yb {
namespace tablet {

using AllowedHistoryCutoffProvider =
    std::function<docdb::HistoryCutoff(RaftGroupMetadata*)>;

using IsTransactionalXClusterTargetProvider = std::function<bool(const NamespaceId&)>;

// History retention policy used by a tablet. It is based on pending reads and a fixed retention
// interval configured by the user.
class TabletRetentionPolicy : public docdb::HistoryRetentionPolicy {
 public:
  struct ReaderToken {
    size_t shard = 0;
    std::multiset<HybridTime>::iterator it;
  };

  explicit TabletRetentionPolicy(
      server::ClockPtr clock, const AllowedHistoryCutoffProvider& allowed_history_cutoff_provider,
      RaftGroupMetadata* metadata,
      const IsTransactionalXClusterTargetProvider& is_transactional_xcluster_target_provider);

  docdb::HistoryRetentionDirective GetRetentionDirective() override;

  // Returns history cutoff without updating committed_history_cutoff_.
  HybridTime ProposedHistoryCutoff() override;

  // Tries to update history cutoff to proposed value, not allowing it to decrease.
  // Returns new committed history cutoff value.
  docdb::HistoryCutoff UpdateCommittedHistoryCutoff(
      docdb::HistoryCutoff new_value);

  // Seeds the committed history cutoff and the floor for compaction primary cutoffs from the
  // history cutoff in the flushed frontier: the highest cutoff of a past compaction or, with
  // propagation, of a propagated history cutoff operation.
  void SeedHistoryCutoffFromFlushedFrontier(docdb::HistoryCutoff value);

  // Returns history cutoff for propagation.
  // It is used at tablet leader while creating request for peer.
  // Invalid hybrid time is returned when history cutoff should not be propagated.
  // For instance it could happen if we already have big enough history cutoff or propagated it
  // recently.
  docdb::HistoryCutoff HistoryCutoffToPropagate(HybridTime last_write_ht);

  // Register/Unregister a read operation, with an associated timestamp, for the purpose of
  // tracking the oldest read point. Register returns the token to pass to Unregister.
  Result<ReaderToken> RegisterReaderTimestamp(HybridTime timestamp);
  void UnregisterReaderTimestamp(const ReaderToken& token);

  void EnableHistoryCutoffPropagation(bool value);

 private:
  struct ActiveReaders {
    HybridTime earliest;
    size_t count = 0;
  };

  class ReaderShard : public CpuShard {
   public:
    using Iterator = std::multiset<HybridTime>::iterator;

    // Registers timestamp. One below the earliest allowed read time is registered only if
    // check_too_old(earliest_allowed_read_ht) returns OK.
    template <class CheckTooOld>
    Result<Iterator> Register(HybridTime timestamp, const CheckTooOld& check_too_old)
        EXCLUDES(mutex_);

    void Unregister(Iterator it) EXCLUDES(mutex_);

    // The Unlocked variants assert that mutex_ is held, as when all shards are locked.
    void AddTo(ActiveReaders& active_readers) const EXCLUDES(mutex_);
    void AddToUnlocked(ActiveReaders& active_readers) const;

    void SetEarliestAllowedReadHt(HybridTime value) EXCLUDES(mutex_);
    void SetEarliestAllowedReadHtUnlocked(HybridTime value);

   private:
    std::multiset<HybridTime> readers_ GUARDED_BY(mutex_);
    // Copy of GetEarliestAllowedReadHt(), checked by Register.
    HybridTime earliest_allowed_read_ht_ GUARDED_BY(mutex_) = HybridTime::kMin;
  };
  using ReaderShards = CpuSharded<ReaderShard>;

  bool ShouldRetainDeleteMarkersInMajorCompaction() const;
  docdb::HistoryCutoff ProvidedAllowedCutoff();
  docdb::HistoryCutoff EffectiveHistoryCutoff(
      const docdb::HistoryCutoff& provided_allowed_cutoff, const ActiveReaders& readers);

  // Check proposed history cutoff against other restrictions (for instance min reading timestamp),
  // and returns most close value that satisfies them.
  docdb::HistoryCutoff SanitizeHistoryCutoff(
      docdb::HistoryCutoff proposed_history_cutoff,
      const docdb::HistoryCutoff& provided_allowed_cutoff, const ActiveReaders& readers);

  HybridTime GetEarliestAllowedReadHt() REQUIRES(mutex_);

  void ApplyUsedHistoryCutoffFloor(docdb::HistoryCutoff* history_cutoff) REQUIRES(mutex_);

  // The Unlocked variants require all reader shards to be locked; the others lock one at a time.
  ActiveReaders GetActiveReaders();
  ActiveReaders GetActiveReadersUnlocked() REQUIRES(reader_shards_);
  void PublishEarliestAllowedReadHt() REQUIRES(mutex_);
  void PublishEarliestAllowedReadHtUnlocked() REQUIRES(mutex_, reader_shards_);

  const std::string& LogPrefix() const {
    return log_prefix_;
  }

  const server::ClockPtr clock_;
  const AllowedHistoryCutoffProvider allowed_history_cutoff_provider_;
  const IsTransactionalXClusterTargetProvider is_transactional_xcluster_target_provider_;
  RaftGroupMetadata& metadata_;
  const bool is_sys_catalog_;
  const std::string log_prefix_;
  const bool apply_history_cutoff_floor_;

  mutable absl::Mutex mutex_;
  // Readers register in the shard of their CPU, so concurrent reads of a tablet do not contend on
  // one mutex. Shard locks are taken after mutex_.
  ReaderShards reader_shards_;
  docdb::HistoryCutoff committed_history_cutoff_information_ GUARDED_BY(mutex_)
      = { HybridTime::kMin, HybridTime::kMin };
  // Highest primary cutoff handed out by GetRetentionDirective or found in the flushed frontier at
  // open. Unlike committed_history_cutoff_information_, UpdateCommittedHistoryCutoff does not
  // advance it, because a propagated cutoff can be above an active local reader.
  HybridTime used_history_cutoff_floor_ GUARDED_BY(mutex_);
  CoarseTimePoint next_history_cutoff_propagation_ GUARDED_BY(mutex_) = CoarseTimePoint::min();
  int disable_counter_ GUARDED_BY(mutex_) = 0;
};

// Registers a read point with the tablet's retention policy for its lifetime, so compaction keeps
// the history the read needs. The policy must outlive this object.
class ScopedReadOperation {
 public:
  ScopedReadOperation() = default;

  ScopedReadOperation(ScopedReadOperation&& rhs)
      : policy_(std::exchange(rhs.policy_, nullptr)), read_time_(rhs.read_time_),
        reader_token_(rhs.reader_token_) {
  }

  ScopedReadOperation& operator=(ScopedReadOperation&& rhs);

  static Result<ScopedReadOperation> Create(
      AbstractTablet* tablet,
      RequireLease require_lease,
      ReadHybridTime read_time);

  ScopedReadOperation(const ScopedReadOperation&) = delete;
  void operator=(const ScopedReadOperation&) = delete;

  ~ScopedReadOperation();

  const ReadHybridTime& read_time() const { return read_time_; }

  void Reset();

 private:
  ScopedReadOperation(
      TabletRetentionPolicy* policy, const ReadHybridTime& read_time,
      const TabletRetentionPolicy::ReaderToken& reader_token);

  TabletRetentionPolicy* policy_ = nullptr;
  ReadHybridTime read_time_;
  TabletRetentionPolicy::ReaderToken reader_token_;
};

class HistoryCutoffPropagationDisabler {
 public:
  explicit HistoryCutoffPropagationDisabler(TabletRetentionPolicy* policy) : policy_(policy) {
    policy_->EnableHistoryCutoffPropagation(false);
  }

  ~HistoryCutoffPropagationDisabler() {
    policy_->EnableHistoryCutoffPropagation(true);
  }

 private:
  TabletRetentionPolicy* policy_;
};

}  // namespace tablet
}  // namespace yb
