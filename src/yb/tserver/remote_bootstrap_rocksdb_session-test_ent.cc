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

#include "yb/tserver/remote_bootstrap_session-test.h"

#include <array>

#include "yb/consensus/log.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/tablet_snapshots.h"
#include "yb/tablet/operations/snapshot_operation.h"

namespace yb::tserver {

using std::string;
using std::vector;

static const string kSnapshotId = "0123456789ABCDEF0123456789ABCDEF";
static const string kTwoTierPathsSnapshotId = "FEDCBA9876543210FEDCBA9876543210";

class RemoteBootstrapRocksDBTest : public RemoteBootstrapSessionTest {
 public:
  RemoteBootstrapRocksDBTest() : RemoteBootstrapSessionTest(YQL_TABLE_TYPE) {}

  void InitSession() override {
    CreateSnapshot();
    RemoteBootstrapSessionTest::InitSession();
  }

  virtual void CreateSnapshot() {
    LOG(INFO) << "Creating Snapshot " << kSnapshotId << " ...";
    tablet::SnapshotOperation operation(tablet());
    auto& request = *operation.AllocateRequest();
    request.ref_snapshot_id(kSnapshotId);
    operation.set_hybrid_time(tablet()->clock()->Now());
    operation.set_op_id(tablet_peer_->log()->GetLatestEntryOpId());
    ASSERT_OK(tablet()->snapshots().Create(&operation));

    // Create extra file to check that it will not break snapshot files collecting
    // inside RemoteBootstrapSession::InitSession().
    const string top_snapshots_dir = tablet()->metadata()->snapshots_dir();
    const string snapshot_dir = JoinPathSegments(top_snapshots_dir, kSnapshotId);
    ASSERT_TRUE(env_->FileExists(snapshot_dir));

    const string extra_file = snapshot_dir + ".sha256";
    ASSERT_FALSE(env_->FileExists(extra_file));
    {
      std::unique_ptr<WritableFile> writer;
      ASSERT_OK(env_->NewWritableFile(extra_file, &writer));
      ASSERT_OK(writer->Append(Slice("012345")));
      ASSERT_OK(writer->Flush(WritableFile::FLUSH_SYNC));
      ASSERT_OK(writer->Close());
    }
    ASSERT_TRUE(env_->FileExists(extra_file));

    // Remote bootstrap must not advertise temporary or logically deleted snapshot directories.
    const std::array ignored_snapshot_dirs = {
        JoinPathSegments(top_snapshots_dir, "incomplete-snapshot.tmp"),
        tablet::TabletSnapshots::DeletedSnapshotDir(
            JoinPathSegments(top_snapshots_dir, "deleted-snapshot"), OpId(1, 1)),
    };
    for (const auto& ignored_snapshot_dir : ignored_snapshot_dirs) {
      ASSERT_OK(env_->CreateDirs(ignored_snapshot_dir));
      std::unique_ptr<WritableFile> ignored_file;
      ASSERT_OK(env_->NewWritableFile(
          JoinPathSegments(ignored_snapshot_dir, "ignored.sst"), &ignored_file));
      ASSERT_OK(ignored_file->Append(Slice("ignored")));
      ASSERT_OK(ignored_file->Close());
    }
  }

  // Gives the tablet a second tier path, and adds a snapshot that has a directory on it, as a
  // snapshot of a tablet with SST files on that tier path does.
  void AddSnapshotOnTwoTierPaths() {
    const auto& meta = tablet()->metadata();
    const auto home_dir = meta->rocksdb_dir();
    const auto other_dir = GetTestPath("other_disk") +
        home_dir.substr(tablet::GetDataRootFromTabletDir(home_dir).size());
    meta->TEST_SetTierPaths({
        tablet::TierPathInfo{.path_id = 0, .tier = "ssd", .path = home_dir},
        tablet::TierPathInfo{.path_id = 1, .tier = "hdd", .path = other_dir},
    });

    const auto snapshot_dirs = meta->TierPathDirs(
        JoinPathSegments(meta->snapshots_dir(), kTwoTierPathsSnapshotId));
    ASSERT_EQ(snapshot_dirs.size(), 2);
    ASSERT_TRUE(snapshot_dirs[1].starts_with(GetTestPath("other_disk"))) << snapshot_dirs[1];
    for (const auto& snapshot_dir : snapshot_dirs) {
      ASSERT_OK(env_->CreateDirs(snapshot_dir));
      std::unique_ptr<WritableFile> file;
      ASSERT_OK(env_->NewWritableFile(JoinPathSegments(snapshot_dir, "000010.sst"), &file));
      ASSERT_OK(file->Append(Slice("not sent")));
      ASSERT_OK(file->Close());
    }
  }

  void CheckSuperBlockHasSnapshotFields() {
    auto superblock = session_->tablet_superblock();
    LOG(INFO) << superblock.ShortDebugString();

    const auto& kv_store = superblock.kv_store();
    ASSERT_TRUE(kv_store.has_rocksdb_dir());

    const string& rocksdb_dir = kv_store.rocksdb_dir();
    ASSERT_TRUE(env_->FileExists(rocksdb_dir));

    const string top_snapshots_dir = tablet::TabletSnapshots::SnapshotsDirName(rocksdb_dir);
    ASSERT_TRUE(env_->FileExists(top_snapshots_dir));

    const string snapshot_dir = JoinPathSegments(top_snapshots_dir, kSnapshotId);
    ASSERT_TRUE(env_->FileExists(snapshot_dir));

    vector<string> snapshot_files;
    ASSERT_OK(env_->GetChildren(snapshot_dir, &snapshot_files));

    // Ignore "." and ".." entries in snapshot_dir.
    ASSERT_EQ(kv_store.snapshot_files().size(), snapshot_files.size() - 2)
        << "KV store snapshot files: " << AsString(kv_store.snapshot_files())
        << ", filesystem: " << AsString(snapshot_files);

    for (int i = 0; i < kv_store.snapshot_files().size(); ++i) {
      const auto& snapshot_file = kv_store.snapshot_files(i);
      const string& snapshot_id = snapshot_file.snapshot_id();
      const string& snapshot_file_name = snapshot_file.file().name();
      const uint64_t snapshot_file_size_bytes = snapshot_file.file().size_bytes();

      ASSERT_EQ(snapshot_id, kSnapshotId);

      const string file_path = JoinPathSegments(snapshot_dir, snapshot_file_name);
      ASSERT_TRUE(env_->FileExists(file_path));

      uint64 file_size_bytes = ASSERT_RESULT(env_->GetFileSize(file_path));
      ASSERT_EQ(snapshot_file_size_bytes, file_size_bytes);
    }
  }
};

TEST_F(RemoteBootstrapRocksDBTest, CheckSuperBlockHasSnapshotFields) {
  CheckSuperBlockHasSnapshotFields();
}

class RemoteSnapshotTransferRocksDBTest : public RemoteBootstrapRocksDBTest {
 public:
  RemoteSnapshotTransferRocksDBTest() : RemoteBootstrapRocksDBTest() {}

  void InitSession() override {
    CreateSnapshot();
    session_.reset(new RemoteBootstrapSession(
        tablet_peer_, "TestSession", "FakeUUID", /*nsessions=*/nullptr));
    ASSERT_OK(session_->InitSnapshotTransferSession());
  }
};

TEST_F(RemoteSnapshotTransferRocksDBTest, CheckSuperBlockHasSnapshotFields) {
  CheckSuperBlockHasSnapshotFields();
}

// Remote bootstrap does not send the SST files a snapshot keeps on the other tier paths yet. Such
// a snapshot is left out of the session, which still starts and still has the other snapshots.
template <class Base>
class WithSnapshotOnTwoTierPaths : public Base {
 public:
  void CreateSnapshot() override {
    // The tablet gets its second tier path only after this snapshot is there, so this one has
    // nothing on it.
    ASSERT_NO_FATAL_FAILURE(Base::CreateSnapshot());
    ASSERT_NO_FATAL_FAILURE(this->AddSnapshotOnTwoTierPaths());
  }

  void CheckSnapshotOnTwoTierPathsIsLeftOut() {
    ASSERT_TRUE(this->env_->FileExists(JoinPathSegments(
        this->tablet()->metadata()->snapshots_dir(), kTwoTierPathsSnapshotId)));
    // Checks that every file of the session is a file of kSnapshotId, and that none is missing.
    ASSERT_NO_FATAL_FAILURE(this->CheckSuperBlockHasSnapshotFields());
  }
};

using RemoteBootstrapTwoTierPathsRocksDBTest =
    WithSnapshotOnTwoTierPaths<RemoteBootstrapRocksDBTest>;
using RemoteSnapshotTransferTwoTierPathsRocksDBTest =
    WithSnapshotOnTwoTierPaths<RemoteSnapshotTransferRocksDBTest>;

TEST_F(RemoteBootstrapTwoTierPathsRocksDBTest, LeavesOutSnapshotOnTwoTierPaths) {
  CheckSnapshotOnTwoTierPathsIsLeftOut();
}

TEST_F(RemoteSnapshotTransferTwoTierPathsRocksDBTest, LeavesOutSnapshotOnTwoTierPaths) {
  CheckSnapshotOnTwoTierPathsIsLeftOut();
}

} // namespace yb::tserver
