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

#include <set>
#include <string>
#include <vector>

#include "yb/encryption/encryption.pb.h"

#include "yb/util/status_fwd.h"

namespace yb {

class Slice;

namespace master {

class EncryptionInfoPB;

// Decrypt the universe key registry s, with universe key universe_key.
Result<std::string> DecryptUniverseKeyRegistry(const Slice& s, const Slice& universe_key);

// Rotate a new universe key into the sys catalog. Triggered by the user (yb-admin or YW).
Status RotateUniverseKey(const Slice& old_universe_key,
                         const Slice& new_universe_key,
                         const std::string& new_key_version_id,
                         bool enable,
                         EncryptionInfoPB* encryption_info);

// Change the encryption algorithm recorded in the universe key registry for new files. Encryption
// must be enabled and universe_key must be the latest universe key, which the registry is
// encrypted with.
Status SetEncryptionAlgorithm(
    const Slice& universe_key, encryption::EncryptionAlgorithmPB algorithm,
    EncryptionInfoPB* encryption_info);

// Removes from the universe key registry every key not in keys_in_use. While encryption is enabled
// the latest key is kept, and universe_key must be it, since the registry is encrypted with it;
// while encryption is disabled the registry is stored in plaintext and universe_key is unused.
// Returns the ids of the removed keys. With dry_run, encryption_info is left unchanged.
Result<std::vector<std::string>> PruneUniverseKeys(
    const Slice& universe_key, const std::set<std::string>& keys_in_use, bool dry_run,
    EncryptionInfoPB* encryption_info);
} // namespace master
} // namespace yb
