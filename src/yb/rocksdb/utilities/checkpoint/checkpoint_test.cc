//  Copyright (c) 2011-present, Facebook, Inc.  All rights reserved.
//  This source code is licensed under the BSD-style license found in the
//  LICENSE file in the root directory of this source tree. An additional grant
//  of patent rights can be found in the PATENTS file in the same directory.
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
// Copyright (c) 2011 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

// Syncpoint prevents us building and running tests in release

#ifndef OS_WIN
#include <unistd.h>
#endif
#include <algorithm>
#include <iostream>
#include <limits>
#include <thread>
#include <utility>
#include "yb/rocksdb/db/db_impl.h"
#include "yb/rocksdb/port/stack_trace.h"
#include "yb/rocksdb/db.h"
#include "yb/rocksdb/env.h"
#include "yb/rocksdb/utilities/checkpoint.h"
#include "yb/rocksdb/util/testharness.h"
#include "yb/rocksdb/util/testutil.h"

#include "yb/util/sync_point.h"
#include "yb/util/test_util.h"

namespace rocksdb {
class DBTest : public RocksDBTest {
 protected:
  // Sequence of option configurations to try
  enum OptionConfig {
    kDefault = 0,
  };
  int option_config_;

 public:
  std::string dbname_;
  std::string alternative_wal_dir_;
  Env* env_;
  DB* db_;
  Options last_options_;
  std::vector<ColumnFamilyHandle*> handles_;

  DBTest() : env_(Env::Default()) {
    env_->SetBackgroundThreads(1, Env::LOW);
    env_->SetBackgroundThreads(1, Env::HIGH);
    dbname_ = test::TmpDir(env_) + "/db_test";
    alternative_wal_dir_ = dbname_ + "/wal";
    auto options = CurrentOptions();
    auto delete_options = options;
    delete_options.wal_dir = alternative_wal_dir_;
    EXPECT_OK(DestroyDB(dbname_, delete_options));
    // Destroy it for not alternative WAL dir is used.
    EXPECT_OK(DestroyDB(dbname_, options));
    db_ = nullptr;
    Reopen(options);
  }

  ~DBTest() {
    yb::SyncPoint::GetInstance()->DisableProcessing();
    yb::SyncPoint::GetInstance()->LoadDependency({});
    yb::SyncPoint::GetInstance()->ClearAllCallBacks();
    Close();
    Options options;
    options.db_paths.emplace_back(dbname_, 0);
    options.db_paths.emplace_back(dbname_ + "_2", 0);
    options.db_paths.emplace_back(dbname_ + "_3", 0);
    options.db_paths.emplace_back(dbname_ + "_4", 0);
    EXPECT_OK(DestroyDB(dbname_, options));
  }

  // Return the current option configuration.
  Options CurrentOptions() {
    Options options;
    options.env = env_;
    options.create_if_missing = true;
    return options;
  }

  void CreateColumnFamilies(const std::vector<std::string>& cfs,
                            const Options& options) {
    ColumnFamilyOptions cf_opts(options);
    size_t cfi = handles_.size();
    handles_.resize(cfi + cfs.size());
    for (auto cf : cfs) {
      ASSERT_OK(db_->CreateColumnFamily(cf_opts, cf, &handles_[cfi++]));
    }
  }

  void CreateAndReopenWithCF(const std::vector<std::string>& cfs,
                             const Options& options) {
    CreateColumnFamilies(cfs, options);
    std::vector<std::string> cfs_plus_default = cfs;
    cfs_plus_default.insert(cfs_plus_default.begin(), kDefaultColumnFamilyName);
    ReopenWithColumnFamilies(cfs_plus_default, options);
  }

  void ReopenWithColumnFamilies(const std::vector<std::string>& cfs,
                                const std::vector<Options>& options) {
    ASSERT_OK(TryReopenWithColumnFamilies(cfs, options));
  }

  void ReopenWithColumnFamilies(const std::vector<std::string>& cfs,
                                const Options& options) {
    ASSERT_OK(TryReopenWithColumnFamilies(cfs, options));
  }

  Status TryReopenWithColumnFamilies(
      const std::vector<std::string>& cfs,
      const std::vector<Options>& options) {
    Close();
    EXPECT_EQ(cfs.size(), options.size());
    std::vector<ColumnFamilyDescriptor> column_families;
    for (size_t i = 0; i < cfs.size(); ++i) {
      column_families.push_back(ColumnFamilyDescriptor(cfs[i], options[i]));
    }
    DBOptions db_opts = DBOptions(options[0]);
    return DB::Open(db_opts, dbname_, column_families, &handles_, &db_);
  }

  Status TryReopenWithColumnFamilies(const std::vector<std::string>& cfs,
                                     const Options& options) {
    Close();
    std::vector<Options> v_opts(cfs.size(), options);
    return TryReopenWithColumnFamilies(cfs, v_opts);
  }

  void Reopen(const Options& options) {
    ASSERT_OK(TryReopen(options));
  }

  void Close() {
    for (auto h : handles_) {
      delete h;
    }
    handles_.clear();
    delete db_;
    db_ = nullptr;
  }

  void DestroyAndReopen(const Options& options) {
    // Destroy using last options
    Destroy(last_options_);
    ASSERT_OK(TryReopen(options));
  }

  void Destroy(const Options& options) {
    Close();
    ASSERT_OK(DestroyDB(dbname_, options));
  }

  Status ReadOnlyReopen(const Options& options) {
    return DB::OpenForReadOnly(options, dbname_, &db_);
  }

  Status TryReopen(const Options& options) {
    Close();
    last_options_ = options;
    return DB::Open(options, dbname_, &db_);
  }

  Status Flush(int cf = 0) {
    if (cf == 0) {
      return db_->Flush(FlushOptions());
    } else {
      return db_->Flush(FlushOptions(), handles_[cf]);
    }
  }

  Status Put(const Slice& k, const Slice& v, WriteOptions wo = WriteOptions()) {
    return db_->Put(wo, k, v);
  }

  Status Put(int cf, const Slice& k, const Slice& v,
             WriteOptions wo = WriteOptions()) {
    return db_->Put(wo, handles_[cf], k, v);
  }

  Status Delete(const std::string& k) {
    return db_->Delete(WriteOptions(), k);
  }

  Status Delete(int cf, const std::string& k) {
    return db_->Delete(WriteOptions(), handles_[cf], k);
  }

  std::string Get(const std::string& k, const Snapshot* snapshot = nullptr) {
    ReadOptions options;
    options.verify_checksums = true;
    options.snapshot = snapshot;
    std::string result;
    Status s = db_->Get(options, k, &result);
    if (s.IsNotFound()) {
      result = "NOT_FOUND";
    } else if (!s.ok()) {
      result = s.ToString();
    }
    return result;
  }

  std::string Get(int cf, const std::string& k,
                  const Snapshot* snapshot = nullptr) {
    ReadOptions options;
    options.verify_checksums = true;
    options.snapshot = snapshot;
    std::string result;
    Status s = db_->Get(options, handles_[cf], k, &result);
    if (s.IsNotFound()) {
      result = "NOT_FOUND";
    } else if (!s.ok()) {
      result = s.ToString();
    }
    return result;
  }

  // Number of files in dir with a name that ends with suffix, 0 when there is no such directory.
  size_t NumFilesWithSuffix(const std::string& dir, const std::string& suffix) {
    std::vector<std::string> files;
    if (!env_->GetChildren(dir, &files).ok()) {
      return 0;
    }
    return std::count_if(files.begin(), files.end(), [&suffix](const std::string& file) {
      return file.ends_with(suffix);
    });
  }

  size_t NumSstFiles(const std::string& dir) {
    return NumFilesWithSuffix(dir, ".sst");
  }

  // Number of directories a failed or interrupted checkpoint left next to its directories.
  size_t NumTmpCheckpointDirs() {
    std::vector<std::string> files;
    EXPECT_OK(env_->GetChildren(test::TmpDir(env_), &files));
    return std::count_if(files.begin(), files.end(), [](const std::string& file) {
      return file.find(".tmp.") != std::string::npos;
    });
  }

  // Opens the DB with two db_paths, and flushes one SST file to each of them.
  void OpenWithSstFileOnEachOfTwoDbPaths(const std::string& db_path1, Options* options) {
    options->disable_auto_compactions = true;
    options->db_paths.emplace_back(dbname_, std::numeric_limits<uint64_t>::max());
    options->db_paths.emplace_back(db_path1, std::numeric_limits<uint64_t>::max());
    DestroyAndReopen(*options);

    ASSERT_OK(Put("k0", "v0"));
    ASSERT_OK(Flush());
    ASSERT_OK(db_->SetOptions({{"target_path_id", "1"}}));
    ASSERT_OK(Put("k1", "v1"));
    ASSERT_OK(Flush());
    ASSERT_EQ(1, NumSstFiles(dbname_));
    ASSERT_EQ(1, NumSstFiles(db_path1));
  }
};

TEST_F(DBTest, GetSnapshotLink) {
    Options options;
    const std::string snapshot_name = test::TmpDir(env_) + "/snapshot";
    DB* snapshotDB;
    ReadOptions roptions;
    std::string result;

    options = CurrentOptions();
    delete db_;
    db_ = nullptr;
    ASSERT_OK(DestroyDB(dbname_, options));
    if (env_->DirExists(snapshot_name)) {
      ASSERT_OK(DestroyDB(snapshot_name, options));
      ASSERT_OK(env_->DeleteDir(snapshot_name));
    }

    // Create a database
    Status s;
    options.create_if_missing = true;
    ASSERT_OK(DB::Open(options, dbname_, &db_));
    std::string key = std::string("foo");
    ASSERT_OK(Put(key, "v1"));
    // Take a snapshot
    ASSERT_OK(checkpoint::CreateCheckpoint(db_, snapshot_name));
    // Overwrite the snapshot.
    ASSERT_OK(checkpoint::CreateCheckpoint(db_, snapshot_name));
    ASSERT_OK(Put(key, "v2"));
    ASSERT_EQ("v2", Get(key));
    ASSERT_OK(Flush());
    ASSERT_EQ("v2", Get(key));
    // Open snapshot and verify contents while DB is running
    options.create_if_missing = false;
    ASSERT_OK(DB::Open(options, snapshot_name, &snapshotDB));
    ASSERT_OK(snapshotDB->Get(roptions, key, &result));
    ASSERT_EQ("v1", result);
    delete snapshotDB;
    snapshotDB = nullptr;
    delete db_;
    db_ = nullptr;

    // Destroy original DB
    ASSERT_OK(DestroyDB(dbname_, options));

    // Open snapshot and verify contents
    options.create_if_missing = false;
    dbname_ = snapshot_name;
    ASSERT_OK(DB::Open(options, dbname_, &db_));
    ASSERT_EQ("v1", Get(key));
    delete db_;
    db_ = nullptr;
    ASSERT_OK(DestroyDB(dbname_, options));

    // Restore DB name
    dbname_ = test::TmpDir(env_) + "/db_test";
}

TEST_F(DBTest, CheckpointCF) {
  Options options = CurrentOptions();
  CreateAndReopenWithCF({"one", "two", "three", "four", "five"}, options);
  yb::SyncPoint::GetInstance()->LoadDependency(
      {{"DBTest::CheckpointCF:2",
        "DBImpl::GetLiveFiles:2"},
       {"DBImpl::GetLiveFiles:1",
        "DBTest::CheckpointCF:1"}});

  yb::SyncPoint::GetInstance()->EnableProcessing();

  ASSERT_OK(Put(0, "Default", "Default"));
  ASSERT_OK(Put(1, "one", "one"));
  ASSERT_OK(Put(2, "two", "two"));
  ASSERT_OK(Put(3, "three", "three"));
  ASSERT_OK(Put(4, "four", "four"));
  ASSERT_OK(Put(5, "five", "five"));

  const std::string snapshot_name = test::TmpDir(env_) + "/snapshot";
  DB* snapshotDB;
  ReadOptions roptions;
  std::string result;
  std::vector<ColumnFamilyHandle*> cphandles;

  ASSERT_OK(DestroyDB(snapshot_name, options));
  if (env_->DirExists(snapshot_name)) {
    ASSERT_OK(env_->DeleteDir(snapshot_name));
  }

  Status s;
  // Take a snapshot
  std::thread t([&]() {
    ASSERT_OK(checkpoint::CreateCheckpoint(db_, snapshot_name));
  });
  TEST_SYNC_POINT("DBTest::CheckpointCF:1");
  ASSERT_OK(Put(0, "Default", "Default1"));
  ASSERT_OK(Put(1, "one", "eleven"));
  ASSERT_OK(Put(2, "two", "twelve"));
  ASSERT_OK(Put(3, "three", "thirteen"));
  ASSERT_OK(Put(4, "four", "fourteen"));
  ASSERT_OK(Put(5, "five", "fifteen"));
  TEST_SYNC_POINT("DBTest::CheckpointCF:2");
  t.join();
  yb::SyncPoint::GetInstance()->DisableProcessing();
  ASSERT_OK(Put(1, "one", "twentyone"));
  ASSERT_OK(Put(2, "two", "twentytwo"));
  ASSERT_OK(Put(3, "three", "twentythree"));
  ASSERT_OK(Put(4, "four", "twentyfour"));
  ASSERT_OK(Put(5, "five", "twentyfive"));
  ASSERT_OK(Flush());

  // Open snapshot and verify contents while DB is running
  options.create_if_missing = false;
  std::vector<std::string> cfs;
  cfs = {kDefaultColumnFamilyName, "one", "two", "three", "four", "five"};
  std::vector<ColumnFamilyDescriptor> column_families;
    for (size_t i = 0; i < cfs.size(); ++i) {
      column_families.push_back(ColumnFamilyDescriptor(cfs[i], options));
    }
  ASSERT_OK(DB::Open(options, snapshot_name,
        column_families, &cphandles, &snapshotDB));
  ASSERT_OK(snapshotDB->Get(roptions, cphandles[0], "Default", &result));
  ASSERT_EQ("Default1", result);
  ASSERT_OK(snapshotDB->Get(roptions, cphandles[1], "one", &result));
  ASSERT_EQ("eleven", result);
  ASSERT_OK(snapshotDB->Get(roptions, cphandles[2], "two", &result));
  for (auto h : cphandles) {
      delete h;
  }
  cphandles.clear();
  delete snapshotDB;
  snapshotDB = nullptr;
  ASSERT_OK(DestroyDB(snapshot_name, options));
}

// A hard link cannot cross disks, so the files of each db path go to the checkpoint directory
// given for that path.
TEST_F(DBTest, CheckpointWithDbPaths) {
  const std::string db_path1 = dbname_ + "_2";
  const std::vector<std::string> checkpoint_dirs = {
      test::TmpDir(env_) + "/checkpoint", test::TmpDir(env_) + "/checkpoint_path1"};
  Options checkpoint_options = CurrentOptions();
  checkpoint_options.create_if_missing = false;
  for (const auto& dir : checkpoint_dirs) {
    checkpoint_options.db_paths.emplace_back(dir, std::numeric_limits<uint64_t>::max());
  }
  ASSERT_OK(DestroyDB(checkpoint_dirs[0], checkpoint_options));

  Options options = CurrentOptions();
  ASSERT_NO_FATALS(OpenWithSstFileOnEachOfTwoDbPaths(db_path1, &options));

  ASSERT_OK(checkpoint::CreateCheckpoint(db_, checkpoint_dirs));
  ASSERT_EQ(1, NumSstFiles(checkpoint_dirs[0]));
  ASSERT_EQ(1, NumSstFiles(checkpoint_dirs[1]));
  ASSERT_OK(env_->FileExists(checkpoint_dirs[0] + "/CURRENT"));
  ASSERT_TRUE(env_->FileExists(checkpoint_dirs[1] + "/CURRENT").IsNotFound());
  ASSERT_EQ(0, NumTmpCheckpointDirs());

  // Must not show up in the checkpoint.
  ASSERT_OK(Put("k2", "v2"));
  ASSERT_OK(Flush());

  DB* checkpoint_db = nullptr;
  ASSERT_OK(DB::Open(checkpoint_options, checkpoint_dirs[0], &checkpoint_db));
  std::string value;
  ASSERT_OK(checkpoint_db->Get(ReadOptions(), "k0", &value));
  ASSERT_EQ("v0", value);
  ASSERT_OK(checkpoint_db->Get(ReadOptions(), "k1", &value));
  ASSERT_EQ("v1", value);
  ASSERT_TRUE(checkpoint_db->Get(ReadOptions(), "k2", &value).IsNotFound());
  delete checkpoint_db;
  ASSERT_OK(DestroyDB(checkpoint_dirs[0], checkpoint_options));
}

// The directory of a db path is created only for a file to link into it.
TEST_F(DBTest, CheckpointWithDbPathWithoutFiles) {
  const std::string db_path1 = dbname_ + "_2";
  const std::vector<std::string> checkpoint_dirs = {
      test::TmpDir(env_) + "/checkpoint", test::TmpDir(env_) + "/checkpoint_path1"};
  Options options = CurrentOptions();
  ASSERT_OK(DestroyDB(checkpoint_dirs[0], options));
  options.db_paths.emplace_back(dbname_, std::numeric_limits<uint64_t>::max());
  options.db_paths.emplace_back(db_path1, std::numeric_limits<uint64_t>::max());
  DestroyAndReopen(options);

  ASSERT_OK(Put("k0", "v0"));
  ASSERT_OK(Flush());
  ASSERT_EQ(1, NumSstFiles(dbname_));
  ASSERT_EQ(0, NumSstFiles(db_path1));

  ASSERT_OK(checkpoint::CreateCheckpoint(db_, checkpoint_dirs));
  ASSERT_EQ(1, NumSstFiles(checkpoint_dirs[0]));
  ASSERT_FALSE(env_->DirExists(checkpoint_dirs[1]));
  ASSERT_EQ(0, NumTmpCheckpointDirs());
  ASSERT_OK(DestroyDB(checkpoint_dirs[0], CurrentOptions()));
}

// A checkpoint that would miss an SST file has to fail, and to leave nothing behind.
TEST_F(DBTest, CheckpointWithoutDirForDbPath) {
  const std::string db_path1 = dbname_ + "_2";
  const std::string checkpoint_dir = test::TmpDir(env_) + "/checkpoint";
  ASSERT_OK(DestroyDB(checkpoint_dir, CurrentOptions()));

  Options options = CurrentOptions();
  ASSERT_NO_FATALS(OpenWithSstFileOnEachOfTwoDbPaths(db_path1, &options));

  auto status = checkpoint::CreateCheckpoint(db_, checkpoint_dir);
  ASSERT_TRUE(status.IsIllegalState()) << status;
  ASSERT_FALSE(env_->DirExists(checkpoint_dir));

  status = checkpoint::CreateCheckpoint(db_, std::vector<std::string>{checkpoint_dir, ""});
  ASSERT_TRUE(status.IsIllegalState()) << status;
  ASSERT_FALSE(env_->DirExists(checkpoint_dir));
  ASSERT_EQ(0, NumTmpCheckpointDirs());
}

}  // namespace rocksdb

int main(int argc, char** argv) {
  rocksdb::port::InstallStackTraceHandler();
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
