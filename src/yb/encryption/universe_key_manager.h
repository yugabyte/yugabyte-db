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
#include <shared_mutex>
#include <unordered_map>
#include <vector>

#include "yb/encryption/encryption.pb.h"
#include "yb/encryption/encryption_util.h"

namespace yb {
namespace encryption {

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
  // null, the key stays in GetUniverseKeysForNewFiles until pin is destroyed.
  Result<UniverseKeyParams> GetLatestUniverseParams(UniverseKeyPin* pin = nullptr);
  // Keys that a file created now, or one still open for writing, may be encrypted with: the latest
  // key if encryption is enabled, and every pinned key.
  Result<std::vector<UniverseKeyId>> GetUniverseKeysForNewFiles();
  Result<bool> IsEncryptionEnabled();
  // Whether the registry holds any universe key. Without one, no file can be encrypted.
  Result<bool> HasUniverseKeys();
  // Algorithm for new files: encryption_algorithm_override if set, otherwise the algorithm recorded
  // in the registry. The algorithm comes from the master, so one this release does not support
  // fails the file write in NewEncryptionParams.
  Result<EncryptionAlgorithmPB> GetEncryptionAlgorithm();
 private:
  friend class UniverseKeyPin;

  void Unpin(const UniverseKeyId& key_id);

  // Registry from master.
  encryption::UniverseKeyRegistryPB universe_key_registry_ GUARDED_BY(mutex_);
  bool received_universe_key_registry_ GUARDED_BY(mutex_) = false;
  // Number of pins on each key, for pruning universe keys. Each encrypted file open for writing
  // pins its key. A new file exists before its key is chosen and before its header reaches disk,
  // which with buffered writes can be as late as close, so a key usage walk that reads it in
  // between sees no key, and by then the key may no longer be the latest. Reading these counts
  // together with the latest key, under mutex_, reports every key such a file can have.
  std::unordered_map<UniverseKeyId, size_t> pinned_keys_ GUARDED_BY(mutex_);
  mutable std::mutex mutex_;
};

} // namespace encryption
} // namespace yb
