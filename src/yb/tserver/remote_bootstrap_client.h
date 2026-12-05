// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.
//
// The following only applies to changes made to this file as part of YugabyteDB development.
//
// Portions Copyright (c) YugabyteDB, Inc.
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

#include <functional>
#include <optional>
#include <string>

#include "yb/consensus/log.pb.h"

#include "yb/tserver/remote_client_base.h"

#include "yb/util/disk_space_checker.h"
#include "yb/util/monotime.h"

namespace yb {

class RemoteBootstrapITest;

namespace tserver {

// Client class for using remote bootstrap to copy a tablet from another host.
// This class is not thread-safe.
//
// TODO:
// * Parallelize download of blocks and WAL segments.
//
struct RemoteBootstrapClientOptions {
  // The tablet requested from the source. When it differs from the local tablet id, Finish
  // rewrites the downloaded superblock's ids to the local one.
  std::optional<TabletId> source_tablet_id;
  // Whether a session that succeeded asks the source to keep it.
  bool keep_session = true;
  bool download_retryable_requests = true;
  bool download_snapshots = true;
  bool download_wal = true;
  // The Begin RPC timeout. Unset: remote_bootstrap_begin_session_timeout_ms.
  std::optional<MonoDelta> begin_session_timeout;
  bool for_local_catalog_copy = false;
  // When set, downloaded RocksDB files are written through this env.
  Env* download_env = nullptr;
  // Upper bound on the FetchData timeout and deadline, below the source's idle timeout.
  std::optional<MonoDelta> max_session_idle_timeout;
  // Roots for a new tablet when Start gets no TSTabletManager.
  std::string data_root_dir;
  std::string wal_root_dir;
};

class RemoteBootstrapClient : public RemoteClientBase {
 public:

  // Construct the remote bootstrap client.
  // 'fs_manager' and 'messenger' must remain valid until this object is destroyed.
  RemoteBootstrapClient(
      const TabletId& tablet_id, FsManager* fs_manager, std::function<bool()> is_cancelled = {},
      RemoteBootstrapClientOptions options = {});

  // Attempt to clean up resources on the remote end by sending an
  // EndRemoteBootstrapSession() RPC
  virtual ~RemoteBootstrapClient();

  // Pass in the existing metadata for a tombstoned tablet, which will be
  // replaced if validation checks pass in Start().
  // 'meta' is the metadata for the tombstoned tablet and 'caller_term' is the
  // term provided by the caller (assumed to be the current leader of the
  // consensus config) for validation purposes.
  // If the consensus metadata exists on disk for this tablet, and if
  // 'caller_term' is lower than the current term stored in that consensus
  // metadata, then this method will fail with a Status::InvalidArgument error.
  Status SetTabletToReplace(const scoped_refptr<tablet::RaftGroupMetadata>& meta,
                            int64_t caller_term);

  // Start up a remote bootstrap session to bootstrap from the specified
  // bootstrap peer. Place a new superblock indicating that remote bootstrap is
  // in progress. If the 'metadata' pointer is passed as NULL, it is ignored,
  // otherwise the RaftGroupMetadata object resulting from the initial remote
  // bootstrap response is returned.
  // ts_manager pointer allows the bootstrap function to assign non-random
  // data and wal directories for the bootstrapped tablets.
  // TODO: Rename these parameters to bootstrap_source_*.
  Status Start(const std::string& bootstrap_peer_uuid,
               rpc::ProxyCache* proxy_cache,
               const HostPort& bootstrap_peer_addr,
               const ServerRegistrationPB& tablet_leader_conn_info,
               const OpId& pending_config_op_id_from_rbs,
               scoped_refptr<tablet::RaftGroupMetadata>* metadata,
               TSTabletManager* ts_manager = nullptr);

  // Runs a "full" remote bootstrap, copying the physical layout of a tablet
  // from the leader of the specified consensus configuration. The client's is_cancelled predicate
  // (see the constructor) is polled on every FetchData retry; when it returns true the download
  // stops retrying and returns ShutdownInProgress, so a bootstrap from a source that is shutting
  // down (or while this server itself is shutting down) exits promptly instead of retrying until
  // session_idle_timeout.
  Status FetchAll(tablet::TabletStatusListener* status_listener);

  // After downloading all files successfully, write out the completed
  // replacement superblock.
  Status Finish() override;

  // Verify that the remote bootstrap was completed successfully by verifying that the ChangeConfig
  // request was propagated. The client's is_cancelled predicate (see the constructor) is polled
  // each iteration; when it returns true the verification is abandoned and a `ShutdownInProgress`
  // status is returned so the RBS flow can exit promptly (e.g. during tserver shutdown, where the
  // leader may never promote this peer to VOTER because the peer is on its way down). Callers
  // should treat `IsShutdownInProgress()` as an expected outcome distinct from a real timeout.
  Status VerifyChangeRoleSucceeded(
      const std::shared_ptr<consensus::Consensus>& shared_consensus);

  // The local catalog copy fields of the Begin response: checkpoint frontiers, settle op id, open
  // transactions and source instance. Valid after Start.
  const BeginRemoteBootstrapSessionResponsePB& local_catalog_copy_begin_response() const {
    return local_catalog_copy_begin_response_;
  }

 private:
  FRIEND_TEST(RemoteBootstrapRocksDBClientTest, TestBeginEndSession);
  friend class yb::RemoteBootstrapITest;

  template <class Component>
  void AddComponent() {
    components_.push_back(std::make_unique<Component>(&downloader_, &new_superblock_));
  }

  // Update the bootstrap StatusListener with a message.
  // The string "RemoteBootstrap: " will be prepended to each message.
  void UpdateStatusMessage(const std::string& message);

  // Download all WAL files sequentially.
  Status DownloadWALs();

  // Download a single WAL file.
  // Assumes the WAL directories have already been created.
  // WAL file is opened with options so that it will fsync() on close.
  Status DownloadWAL(uint64_t wal_segment_seqno);

  // Download the retryable request file.
  // It might be abscent at the remote peer.
  Status DownloadTabletBootstrapStateFile();

  // Write out the Consensus Metadata file based on the ConsensusStatePB
  // downloaded as part of initiating the remote bootstrap session.
  Status WriteConsensusMetadata();

  Status CreateTabletDirectories(const std::string& db_dir, FsManager* fs);

  Status DownloadRocksDBFiles();

  uint64_t GetTotalDataSizeBytes(const tablet::RaftGroupReplicaSuperBlockPB& superblock) const;

  // Called at the beginning of RBS. It checks the data disk ("rocksdb_dir") have enough free space
  // for the rocksdb files in superblock. It also call CheckFreeDiskSpace to check that both disks
  // represented by 'rocksdb_dir' and 'wal_root_dir' have enough free space.
  Status CheckDiskSpace(
      const tablet::RaftGroupReplicaSuperBlockPB& superblock, const std::string& rocksdb_dir,
      const std::string& wal_root_dir);

  // Checks that the data disk and the WAL disks have sufficient free space, regardless of the
  // amount of data to be written. Called at the start of RBS and repeatedly during the download.
  Status CheckFreeDiskSpace();

  void SetInitialRbsProgressInfo();

  // Total number of remote bootstrap sessions. Used to calculate the transmission rate across all
  // the sessions.
  bool downloaded_wal_ = false;     // WAL segments downloaded.
  bool downloaded_blocks_ = false;  // Data blocks downloaded.
  bool downloaded_rocksdb_files_ = false;

  // Session-specific data items.
  bool replace_tombstoned_tablet_ = false;

  // Local tablet metadata file.
  scoped_refptr<tablet::RaftGroupMetadata> meta_;

  // Local Consensus metadata file. This may initially be NULL if this is
  // bootstrapping a new replica (rather than replacing an old one).
  std::unique_ptr<consensus::ConsensusMetadata> cmeta_;

  tablet::TabletStatusListener* status_listener_ = nullptr;
  tablet::RaftGroupReplicaSuperBlockPB new_superblock_;
  std::unique_ptr<consensus::ConsensusStatePB> remote_committed_cstate_;
  OpId pending_config_op_id_from_rbs_;
  tablet::TabletDataState remote_tablet_data_state_;

  std::vector<uint64_t> wal_seqnos_;

  // Components of this remote bootstrap client.
  std::vector<std::unique_ptr<RemoteBootstrapComponent>> components_;

  // First available WAL segment.
  uint64_t first_wal_seqno_ = 0;

  std::optional<log::QuiescentMarkerPB> quiescent_marker_;

  bool download_retryable_requests_;

  std::string bootstrap_source_uuid_;

  const RemoteBootstrapClientOptions options_;
  BeginRemoteBootstrapSessionResponsePB local_catalog_copy_begin_response_;

  // Track the free space on the data and the WAL disks. Initialized by CheckDiskSpace() once the
  // tablet's directories are known.
  std::optional<DiskSpaceChecker> data_disk_checker_;
  std::optional<DiskSpaceChecker> wal_disk_checker_;

  DISALLOW_COPY_AND_ASSIGN(RemoteBootstrapClient);
};

} // namespace tserver
} // namespace yb
