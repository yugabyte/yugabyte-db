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

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "yb/client/client_fwd.h"

#include "yb/common/common_fwd.h"
#include "yb/common/opid.h"
#include "yb/common/transaction.h"
#include "yb/common/wire_protocol.pb.h"

#include "yb/consensus/consensus_fwd.h"
#include "yb/consensus/metadata.pb.h"

#include "yb/fs/fs_manager.h"

#include "yb/gutil/ref_counted.h"
#include "yb/gutil/thread_annotations.h"

#include "yb/tablet/tablet_fwd.h"
#include "yb/tablet/metadata.pb.h"

#include "yb/tserver/local_catalog.pb.h"
#include "yb/tserver/remote_bootstrap.pb.h"
#include "yb/tserver/tserver_fwd.h"

#include "yb/util/enums.h"
#include "yb/util/metrics_fwd.h"
#include "yb/util/monotime.h"
#include "yb/util/net/net_util.h"
#include "yb/util/status.h"

namespace yb {

class Thread;

namespace encryption {
class UniverseKeyManager;
}

namespace tserver {

// The tablet id of the tserver's copy of the system catalog tablet.
extern const char* const kLocalCatalogTabletId;

YB_DEFINE_ENUM(LocalCatalogCopyState,
    // Not started yet.
    (kAbsent)
    // Wiping, downloading and fixing up a checkpoint of a master's system catalog tablet.
    (kBootstrapping)
    // The download is complete; the copy is opening and resolving the transactions it loaded.
    (kOpening)
    // Opened. Pushes are not applied yet, so the copy answers that it keeps no copy.
    (kOpen)
    (kStopped));

// Adjusts a superblock downloaded from a master to the copy: clears the master's restore,
// snapshot schedule, retention, CDC and xCluster state, and sets the last flushed change metadata
// op id to the quiescent marker's op id.
void FixUpLocalCatalogSuperBlock(
    const OpId& marker_op_id, tablet::RaftGroupReplicaSuperBlockPB* superblock);

// The copy's Raft config: the copy as its single voter.
consensus::RaftConfigPB LocalCatalogRaftConfig(const std::string& permanent_uuid);

// A tserver's copy of the master's system catalog tablet, kept in its own FsManager and outside
// TSTabletManager. Its thread bootstraps the copy from a master and opens it.
class LocalCatalogCopy {
 public:
  LocalCatalogCopy(
      TabletServer* server, TSTabletManager* tablet_manager,
      encryption::UniverseKeyManager* universe_key_manager);
  ~LocalCatalogCopy();

  // Opens or creates the copy's FsManager.
  Status Init();

  // Starts the copy's thread.
  Status Start();

  // Stops new work: pushes answer ServiceUnavailable from now on, and the copy's tablet starts
  // shutting down. Needs the messenger to be running.
  void StartShutdown();

  // Joins the copy's thread and completes the shutdown of its tablet. Called after the messenger
  // is shut down.
  void CompleteShutdown();

  // Answers a push from the master leader. Returns ServiceUnavailable once stopped.
  Status HandlePush(const PushCatalogChangesRequestPB& req, PushCatalogChangesResponsePB* resp);

  LocalCatalogCopyState state() const;

  FsManager& fs_manager() { return *fs_manager_; }
  const std::string& permanent_uuid() const;

  std::string DoneFilePath() const;
  std::string SettleFilePath() const;

  // The copy's tablet peer, when open or opening.
  tablet::TabletPeerPtr TEST_tablet_peer() const;

  // Masters a copy session was started on, in order.
  std::vector<std::string> TEST_session_sources() const;

  // The local catalog copy fields of the last Begin response, and the flushed frontiers read from
  // the downloaded intents and regular manifests.
  struct TEST_DownloadInfo {
    BeginRemoteBootstrapSessionResponsePB begin_response;
    std::optional<OpId> manifest_intents_op_id;
    std::optional<OpId> manifest_regular_op_id;
    HybridTime manifest_max_hybrid_time;
  };
  std::vector<TEST_DownloadInfo> TEST_downloads() const;

 private:
  struct Source {
    std::string uuid;
    HostPort host_port;
  };

  struct Metrics;

  void ThreadMain();

  // Wipes the copy, downloads a checkpoint from a master, fixes it up and opens it, once. OK when
  // the copy is open.
  Status BootstrapAndOpen();

  // Shuts the open tablet peer down, if there is one.
  void Quiesce();
  Status Wipe();
  Status WaitForInitDbDone();
  Result<Source> SelectSource();
  Status Download(const Source& source);
  Status FixUp(
      const Source& source, const BeginRemoteBootstrapSessionResponsePB& begin_response,
      const tablet::RaftGroupMetadataPtr& meta);
  Status Open();
  Status OpenCheck(const tablet::TabletPeerPtr& peer);
  Result<GetLocalCatalogTransactionStateResponsePB> Reask(
      const std::vector<TransactionId>& open_ids, bool* rebootstrap);

  void SetState(LocalCatalogCopyState state);
  bool Stopping() const { return stop_.load(std::memory_order_acquire); }
  // Waits up to `delay`, or until the copy is stopped. Returns false when stopped.
  bool WaitUnlessStopped(MonoDelta delay);
  // Waits while `flag` is set, unless the copy is stopped.
  void PauseWhile(const bool& flag, const char* name);
  Result<client::YBClient*> WaitForClient();
  // Avoids the source of a failed attempt, unless the attempt's own Begin timed out and is the
  // first such attempt on that master, which earns the master one more attempt, or its download
  // differs from the source's answer. A source avoided after its Begin timed out is asked to end
  // the copy's sessions.
  void AttemptFailed(const Source& source);
  // Asks the source to end every session this copy holds on it, without waiting for the answer.
  void EndSessionsOnSource(const Source& source);
  // Avoids the master for at least `duration`.
  void AvoidSource(const std::string& uuid, MonoDelta duration);
  static MonoDelta FailedSourceAvoidDuration();
  void MaybeLogProgress();

  std::string LogPrefix() const;

  TabletServer* const server_;
  TSTabletManager* const tablet_manager_;
  encryption::UniverseKeyManager* const universe_key_manager_;

  std::unique_ptr<FsManager> fs_manager_;
  // The FsManager's uuid once Init has opened it, empty before.
  std::string log_prefix_uuid_;
  std::unique_ptr<Metrics> metrics_;

  mutable std::mutex mutex_;
  std::condition_variable stop_cv_;
  LocalCatalogCopyState state_ GUARDED_BY(mutex_) = LocalCatalogCopyState::kAbsent;
  tablet::TabletPeerPtr peer_ GUARDED_BY(mutex_);
  // The peer whose shutdown StartShutdown started.
  tablet::TabletPeerPtr shutting_down_peer_ GUARDED_BY(mutex_);
  std::atomic<bool> stop_{false};

  scoped_refptr<Thread> thread_;

  // Members below are used by the copy's thread only.
  std::unordered_map<std::string, CoarseTimePoint> avoid_until_;
  // Masters that answered a copy session without the copy fields. Never chosen while avoided,
  // even when every master is avoided.
  std::unordered_map<std::string, CoarseTimePoint> old_master_until_;
  // A master whose Begin timed out is tried first on the next attempt.
  std::string preferred_source_uuid_;
  // The master given one more attempt after its Begin timed out. The next failed attempt clears
  // it, whichever master that attempt used.
  std::string timeout_retry_uuid_;
  // Set by the current attempt: its Begin timed out, or its download differs from the answer.
  bool begin_timed_out_ = false;
  bool frontier_mismatch_ = false;
  Source current_source_;
  LocalCatalogBootstrapDonePB done_;
  CoarseTimePoint download_time_;
  CoarseTimePoint first_attempt_time_;
  CoarseTimePoint last_progress_log_time_;
  int64_t attempts_ = 0;
  std::string last_cause_;

  mutable std::mutex test_mutex_;
  std::vector<std::string> TEST_session_sources_ GUARDED_BY(test_mutex_);
  std::vector<TEST_DownloadInfo> TEST_downloads_ GUARDED_BY(test_mutex_);
};

}  // namespace tserver
}  // namespace yb
