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
#include "yb/rocksdb/status_fwd.h"
#include "yb/storage/storage_fwd.h"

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
  // If flushed_frontier is not null, it receives the flushed frontier recorded in the checkpoint's
  // manifest, or null if that manifest has none.
  Status CreateCheckpoint(
      DB* db, const std::string& checkpoint_dir,
      yb::storage::UserFrontierPtr* flushed_frontier = nullptr);

}  // namespace checkpoint
}  // namespace rocksdb
