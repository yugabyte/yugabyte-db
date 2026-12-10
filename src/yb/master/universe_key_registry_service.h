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

// Returns the universe key registry. While encryption is enabled universe_key must be the latest
// key, which the registry is encrypted with; while it is disabled the registry is stored in
// plaintext and universe_key is unused.
Result<encryption::UniverseKeyRegistryPB> ParseUniverseKeyRegistry(
    const Slice& universe_key, const EncryptionInfoPB& encryption_info);

// Removes key_ids from the universe key registry. Fails, changing nothing, if key_ids is empty or
// any of them is not in the registry or is the latest key while encryption is enabled. Whether a
// file still needs a key is the caller's to check. universe_key is as in ParseUniverseKeyRegistry.
Status RemoveUniverseKeys(
    const Slice& universe_key, const std::set<std::string>& key_ids,
    EncryptionInfoPB* encryption_info);

} // namespace master
} // namespace yb
