// Copyright (c) 2011-present, Facebook, Inc.  All rights reserved.
// This source code is licensed under the BSD-style license found in the
// LICENSE file in the root directory of this source tree. An additional grant
// of patent rights can be found in the PATENTS file in the same directory.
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
// A checkpoint is an openable snapshot of a database at a point in time.

#pragma once

#include <string>
#include <vector>

#include "yb/rocksdb/status_fwd.h"

namespace rocksdb {

class DB;

namespace checkpoint {

  // Builds an openable snapshot of RocksDB on the same disk, which
  // accepts an output directory on the same disk, and under the directory
  // (1) hard-linked SST files pointing to existing live SST files
  // SST files will be copied if output directory is on a different filesystem
  // (2) a copied manifest files and other files
  // The directory should not already exist and will be created by this API.
  // The directory will be an absolute path
  Status CreateCheckpoint(DB* db, const std::string& checkpoint_dir);

  // Same, for a DB whose SST files are spread over db_paths: the files of db_paths[i] go to
  // checkpoint_dirs[i], which is expected to be on the same filesystem, so each file is still
  // hard-linked. checkpoint_dirs[0] also gets the MANIFEST and CURRENT. A directory past the
  // first exists on return only if its db path holds a live SST file; the parent of every
  // directory must exist. Fails if a live SST file is on a db path that has no directory here:
  // one past the end of checkpoint_dirs, or with an empty entry.
  Status CreateCheckpoint(DB* db, const std::vector<std::string>& checkpoint_dirs);

}  // namespace checkpoint
}  // namespace rocksdb
