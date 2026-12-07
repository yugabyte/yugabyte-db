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

#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

#include "yb/encryption/encryption.pb.h"
#include "yb/encryption/encryption_util.h"

namespace yb {
namespace encryption {

// Number of pins on each universe key, for pruning universe keys. Each encrypted file open for
// writing pins its key. A new file exists before its key is chosen and before its header reaches
// disk, which with buffered writes can be as late as close, so a key usage walk that reads it in
// between sees no key, and by then the key may no longer be the latest.
class UniverseKeyPins {
 public:
  void Acquire(const UniverseKeyId& key_id) EXCLUDES(mutex_);
  void Release(const UniverseKeyId& key_id) EXCLUDES(mutex_);
  void AddPinnedKeysTo(std::set<UniverseKeyId>* keys) const EXCLUDES(mutex_);

 private:
  mutable std::mutex mutex_;
  std::unordered_map<UniverseKeyId, size_t> counts_ GUARDED_BY(mutex_);
};

// Class is responsible for saving the universe key registry from master on heartbeat for use
// in creating new files and reading exising files.
class UniverseKeyManager {
 public:
  static Result<std::unique_ptr<UniverseKeyManager>> FromKey(
      const std::string& key_id, const Slice& key_data);
  void SetUniverseKeyRegistry(const UniverseKeyRegistryPB& universe_key_registry);
  // From an existing version id, generate encryption params. Used when creating readable files.
  Result<EncryptionParamsPtr> GetUniverseParamsWithVersion(
      const UniverseKeyId& version_id);
  // Get the latest universe key in the registry. Used when creating writable files. If pin is not
  // null, the key counts as in use for new files until pin is destroyed.
  Result<UniverseKeyParams> GetLatestUniverseParams(UniverseKeyPin* pin = nullptr);

  // A key usage walk can miss files that are created, or whose headers reach disk, while it runs.
  // Between these calls, the manager records every key such a file can have: each key that is
  // latest while encryption is enabled, and each pinned key. A tserver behind on the registry can
  // step through several latest keys during one walk, so reading the latest key only before and
  // after it is not enough. Recordings must not overlap.
  Status StartRecordingKeysForNewFiles();
  std::vector<UniverseKeyId> StopRecordingKeysForNewFiles();
  Result<bool> IsEncryptionEnabled();
  // Whether the registry holds a key that new files don't get: any key while encryption is
  // disabled, otherwise a key other than the latest. Only a file under such a key can keep a key in
  // use that a prune could otherwise remove.
  Result<bool> HasStaleUniverseKeys();
  // Algorithm for new files: encryption_algorithm_override if set, otherwise the algorithm recorded
  // in the registry. The algorithm comes from the master, so one this release does not support
  // fails the file write in NewEncryptionParams.
  Result<EncryptionAlgorithmPB> GetEncryptionAlgorithm();
 private:
  void RecordLatestKeyForNewFiles() REQUIRES(mutex_);

  // Registry from master.
  encryption::UniverseKeyRegistryPB universe_key_registry_ GUARDED_BY(mutex_);
  bool received_universe_key_registry_ GUARDED_BY(mutex_) = false;
  // Pins are taken and read under mutex_. UniverseKeyPins locks its own mutex after it.
  const std::shared_ptr<UniverseKeyPins> pins_ = std::make_shared<UniverseKeyPins>();
  std::optional<std::set<UniverseKeyId>> recorded_keys_for_new_files_ GUARDED_BY(mutex_);
  mutable std::mutex mutex_;
};

} // namespace encryption
} // namespace yb
