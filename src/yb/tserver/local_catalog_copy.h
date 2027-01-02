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
#include <string>

#include "yb/common/opid.h"

#include "yb/gutil/ref_counted.h"
#include "yb/gutil/thread_annotations.h"

#include "yb/tablet/tablet_fwd.h"

#include "yb/tserver/local_catalog.pb.h"
#include "yb/tserver/tserver_fwd.h"

#include "yb/util/enums.h"
#include "yb/util/monotime.h"
#include "yb/util/net/net_util.h"
#include "yb/util/status.h"

namespace yb {

class Thread;

namespace tserver {

class MasterLeaderFinder;

YB_DEFINE_ENUM(LocalCatalogCopyState,
    // Not started yet.
    (kAbsent)
    // Copying the master leader's system catalog tablet and opening the copy.
    (kBootstrapping)
    // Opened. Pushes are not applied yet, so the copy answers that it keeps no copy.
    (kOpen)
    (kStopped));

// A tserver's copy of the master's system catalog tablet. Its thread copies the tablet from the
// master leader by remote bootstrap, opens it as a single-peer group of the tserver's own tablet
// manager, outside the tablets the tserver reports, and elects it leader.
class LocalCatalogCopy {
 public:
  LocalCatalogCopy(TabletServer* server, TSTabletManager* tablet_manager);
  ~LocalCatalogCopy();

  // Starts the copy's thread. Needs the messenger.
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

  // The master op id the copy holds every change up to: the last committed op id of the copied
  // log. Unset until the copy is opened.
  OpId applied_op_id() const;

  // The copy's tablet peer, once opened.
  tablet::TabletPeerPtr TEST_tablet_peer() const;

 private:
  struct Metrics;

  void ThreadMain();

  // Copies the master leader's system catalog tablet and opens the copy, once. OK when the copy is
  // open.
  Status BootstrapAndOpen();
  Status DoBootstrapAndOpen(tablet::TabletPeerPtr* peer);
  Status WaitForInitDbDone();
  Result<HostPort> FindMasterLeader(MonoDelta timeout);
  Result<std::string> GetPeerUuid(const HostPort& host_port);

  void SetState(LocalCatalogCopyState state);
  bool Stopping() const { return stop_.load(std::memory_order_acquire); }
  // Waits up to `delay`, or until the copy is stopped. Returns false when stopped.
  bool WaitUnlessStopped(MonoDelta delay);
  // Waits while `flag` is set, unless the copy is stopped.
  void PauseWhile(const bool& flag, const char* name);

  std::string LogPrefix() const;

  TabletServer* const server_;
  TSTabletManager* const tablet_manager_;
  std::unique_ptr<Metrics> metrics_;
  // Created by Start.
  std::unique_ptr<MasterLeaderFinder> finder_;

  mutable std::mutex mutex_;
  std::condition_variable stop_cv_;
  LocalCatalogCopyState state_ GUARDED_BY(mutex_) = LocalCatalogCopyState::kAbsent;
  tablet::TabletPeerPtr peer_ GUARDED_BY(mutex_);
  OpId applied_op_id_ GUARDED_BY(mutex_);
  // The peer whose shutdown StartShutdown started.
  tablet::TabletPeerPtr shutting_down_peer_ GUARDED_BY(mutex_);
  std::atomic<bool> stop_{false};

  scoped_refptr<Thread> thread_;
};

}  // namespace tserver
}  // namespace yb
