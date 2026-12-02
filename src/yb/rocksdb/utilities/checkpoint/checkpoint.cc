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
// Copyright (c) 2012 Facebook.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.


#include "yb/rocksdb/utilities/checkpoint.h"

#ifndef __STDC_FORMAT_MACROS
#define __STDC_FORMAT_MACROS
#endif

#include <inttypes.h>
#include <algorithm>
#include <string>
#include <vector>

#include "yb/ash/wait_state.h"

#include "yb/rocksdb/db/filename.h"
#include "yb/rocksdb/db/wal_manager.h"
#include "yb/rocksdb/db.h"
#include "yb/rocksdb/env.h"
#include "yb/rocksdb/transaction_log.h"
#include "yb/rocksdb/util/file_util.h"
#include "yb/rocksdb/port/port.h"

#include "yb/util/random_util.h"
#include "yb/util/status_log.h"
#include "yb/util/string_util.h"

using std::unique_ptr;

namespace rocksdb {
namespace checkpoint {

namespace {

struct CheckpointDir {
  std::string path;
  // Empty until a file is put in this directory.
  std::string tmp_path;
  bool same_fs = true;
  bool renamed = false;
};

} // namespace

// Builds an openable snapshot of RocksDB on the same disk, which
// accepts an output directory on the same disk, and under the directory
// (1) hard-linked SST files pointing to existing live SST files
// SST files will be copied if output directory is on a different filesystem
// (2) a copied manifest files and other files
// The directory should not already exist and will be created by this API.
// The directory will be an absolute path
Status CreateCheckpoint(DB* db, const std::string& checkpoint_dir) {
  return CreateCheckpoint(db, std::vector<std::string>{checkpoint_dir});
}

Status CreateCheckpoint(DB* db, const std::vector<std::string>& checkpoint_dirs) {
  SCOPED_WAIT_STATUS(RocksDB_CreateCheckpoint);
  if (checkpoint_dirs.empty()) {
    return STATUS(InvalidArgument, "No checkpoint directory");
  }
  auto* env = db->GetCheckpointEnv();
  if (!env->IsPlainText()) {
    return STATUS(InvalidArgument, "db's checkpoint env is not plaintext.");
  }
  const auto& checkpoint_dir = checkpoint_dirs[0];
  std::vector<std::string> live_files;
  std::vector<uint32_t> live_file_path_ids;
  uint64_t manifest_file_size = 0;
  uint64_t sequence_number = db->GetLatestSequenceNumber();
  VectorLogPtr live_wal_files;
  bool delete_checkpoint_dir = false;

  Status s = env->FileExists(checkpoint_dir);
  if (s.ok()) {
    delete_checkpoint_dir = true;
  } else if (!s.IsNotFound()) {
    assert(s.IsIOError());
    return s;
  }

  s = db->DisableFileDeletions();
  if (s.ok()) {
    // this will return live_files prefixed with "/"
    s = db->GetLiveFilesWithPathIds(
        live_files, &live_file_path_ids, &manifest_file_size, true,
        FlushReason::kCheckpointCreation);
  }
  // if we have more than one column family, we need to also get WAL files
  if (s.ok()) {
    s = db->GetSortedWalFiles(&live_wal_files);
  }
  if (!s.ok()) {
    WARN_NOT_OK(db->EnableFileDeletions(false), "Failed to disable file deletions");
    return s;
  }

  size_t wal_size = live_wal_files.size();
  VLOG(1) << "Started the snapshot process -- creating snapshot in directory "
          << checkpoint_dir.c_str();

  const auto tmp_suffix = ".tmp." + ToString(yb::RandomUniformInt<uint64_t>());
  std::vector<CheckpointDir> dirs;
  dirs.reserve(checkpoint_dirs.size());
  for (const auto& dir : checkpoint_dirs) {
    dirs.push_back({.path = dir});
  }
  auto create_tmp_dir = [env, &tmp_suffix](CheckpointDir* dir) -> Status {
    if (!dir->tmp_path.empty()) {
      return Status::OK();
    }
    auto tmp_path = dir->path + tmp_suffix;
    RETURN_NOT_OK(env->CreateDir(tmp_path));
    dir->tmp_path = std::move(tmp_path);
    return Status::OK();
  };

  // create snapshot directory
  s = create_tmp_dir(&dirs[0]);
  const std::string& full_private_path = dirs[0].tmp_path;

  const auto& db_paths = db->GetOptions().db_paths;

  // copy/hard link live_files
  for (size_t i = 0; s.ok() && i < live_files.size(); ++i) {
    uint64_t number;
    FileType type;
    bool ok = ParseFileName(live_files[i], &number, &type);
    if (!ok) {
      s = STATUS(Corruption, "Can't parse file name. This is very bad");
      break;
    }
    // we should only get sst, manifest and current files here
    assert(type == kTableFile || type == kTableSBlockFile || type == kDescriptorFile ||
           type == kCurrentFile);
    assert(live_files[i].size() > 0 && live_files[i][0] == '/');
    std::string src_fname = live_files[i];

    // rules:
    // * if it's kTableFile or kTableSBlockFile, then it's shared
    // * if it's kDescriptorFile, limit the size to manifest_file_size
    // * always copy if cross-device link
    bool is_table_file = type == kTableFile || type == kTableSBlockFile;
    // A table file is in the db path its path id resolves to; everything else is in the DB dir.
    const bool in_db_path = is_table_file && !db_paths.empty();
    const auto path_id = in_db_path ? EffectivePathId(db_paths, live_file_path_ids[i]) : 0;
    if (path_id >= dirs.size() || dirs[path_id].path.empty()) {
      // Not NotSupported: remote bootstrap reads that as a tablet without a RocksDB.
      s = STATUS_FORMAT(
          IllegalState,
          "SST file $0 is on db path $1 ($2), and the checkpoint has no directory for that path",
          number, path_id, db_paths[path_id].path);
      break;
    }
    const std::string& src_dir = in_db_path ? db_paths[path_id].path : db->GetName();
    auto& dir = dirs[path_id];
    s = create_tmp_dir(&dir);
    if (!s.ok()) {
      break;
    }
    if (is_table_file && dir.same_fs) {
      VLOG(1) << "Hard Linking " << src_fname.c_str();
      s = env->LinkFile(src_dir + src_fname, dir.tmp_path + src_fname);
      if (s.IsNotSupported()) {
        dir.same_fs = false;
        s = Status::OK();
      }
    }
    if (!is_table_file || !dir.same_fs) {
      VLOG(1) << "Copying " << src_fname.c_str();
      std::string dest_name = dir.tmp_path + src_fname;
      s = CopyFile(env, src_dir + src_fname, dest_name,
                   type == kDescriptorFile ? manifest_file_size : 0, CopyFileSync::kTrue);
    }
  }
  VLOG(1) << "Number of log files " << live_wal_files.size();

  // Link WAL files. Copy exact size of last one because it is the only one
  // that has changes after the last flush.
  bool same_fs = dirs[0].same_fs;
  for (size_t i = 0; s.ok() && i < wal_size; ++i) {
    if ((live_wal_files[i]->Type() == kAliveLogFile) &&
        (live_wal_files[i]->StartSequence() >= sequence_number)) {
      if (i + 1 == wal_size) {
        VLOG(1) << "Copying " << live_wal_files[i]->PathName().c_str();
        s = CopyFile(env,
                     db->GetOptions().wal_dir + live_wal_files[i]->PathName(),
                     full_private_path + live_wal_files[i]->PathName(),
                     live_wal_files[i]->SizeFileBytes(), CopyFileSync::kTrue);
        break;
      }
      if (same_fs) {
        // we only care about live log files
        VLOG(1) << "Hard Linking " << live_wal_files[i]->PathName().c_str();
        s = env->LinkFile(
             db->GetOptions().wal_dir + live_wal_files[i]->PathName(),
             full_private_path + live_wal_files[i]->PathName());
        if (s.IsNotSupported()) {
          same_fs = false;
          s = Status::OK();
        }
      }
      if (!same_fs) {
        VLOG(1) << "Copying " << live_wal_files[i]->PathName().c_str();
        s = CopyFile(env,
                     db->GetOptions().wal_dir + live_wal_files[i]->PathName(),
                     full_private_path + live_wal_files[i]->PathName(), 0, CopyFileSync::kTrue);
      }
    }
  }

  // we copied all the files, enable file deletions
  auto enable_status = db->EnableFileDeletions(false);
  if (s.ok()) {
    s = enable_status;
  }

  // Move every tmp private dir to its real directory. The first directory holds the MANIFEST and
  // is what makes the checkpoint visible, so it goes last.
  for (size_t i = dirs.size(); s.ok() && i-- > 0;) {
    auto& dir = dirs[i];
    if (dir.path.empty()) {
      continue;
    }
    if (i == 0 ? delete_checkpoint_dir : env->FileExists(dir.path).ok()) {
      const Status s_del = DeleteRecursively(env, dir.path);
      VLOG(1) << "Deleted dir " << dir.path.c_str() << " -- " << s_del.ToString().c_str();
    }
    if (dir.tmp_path.empty()) {
      continue;
    }
    s = env->RenameFile(dir.tmp_path, dir.path);
    if (!s.ok()) {
      break;
    }
    dir.renamed = true;
    unique_ptr<Directory> checkpoint_directory;
    s = env->NewDirectory(dir.path, &checkpoint_directory);
    if (s.ok() && checkpoint_directory != nullptr) {
      s = checkpoint_directory->Fsync();
    }
  }

  if (!s.ok()) {
    // clean all the files we might have created
    RLOG(db->GetOptions().info_log, "Snapshot failed -- %s",
         s.ToString().c_str());
    // we have to delete the dirs and all their children
    for (const auto& dir : dirs) {
      if (dir.tmp_path.empty()) {
        continue;
      }
      const auto& created_path = dir.renamed ? dir.path : dir.tmp_path;
      const Status s_del = DeleteRecursively(env, created_path);
      RLOG(
          db->GetOptions().info_log, "Deleted dir %s -- %s",
          created_path.c_str(), s_del.ToString().c_str());
    }
    return s;
  }

  // here we know that we succeeded and installed the new snapshot
  VLOG(1) << "Checkpoint DONE. All is good";
  VLOG(1) << "Checkpoint sequence number: " << sequence_number;

  return s;
}

}  // namespace checkpoint
}  // namespace rocksdb
