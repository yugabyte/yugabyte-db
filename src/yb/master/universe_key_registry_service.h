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

#include <string>

#include "yb/encryption/encryption.pb.h"

#include "yb/util/status_fwd.h"
#include "yb/util/strongly_typed_bool.h"

namespace yb {

class Slice;

namespace master {

class EncryptionInfoPB;

// Decrypt the universe key registry s, with universe key universe_key.
Result<std::string> DecryptUniverseKeyRegistry(const Slice& s, const Slice& universe_key);

YB_STRONGLY_TYPED_BOOL(RejectShortUniverseKey);

// Rotate a new universe key into the sys catalog. Triggered by the user (yb-admin or YW). A new key
// shorter than the data keys is rejected if reject_short_key or
// encryption_reject_short_universe_key is set, and only logged otherwise.
Status RotateUniverseKey(const Slice& old_universe_key,
                         const Slice& new_universe_key,
                         const std::string& new_key_version_id,
                         bool enable,
                         RejectShortUniverseKey reject_short_key,
                         EncryptionInfoPB* encryption_info);

// Change the encryption algorithm recorded in the universe key registry for new files. Encryption
// must be enabled and universe_key must be the latest universe key, which the registry is
// encrypted with. Fails if universe_key is shorter than the data keys of algorithm.
Status SetEncryptionAlgorithm(
    const Slice& universe_key, encryption::EncryptionAlgorithmPB algorithm,
    EncryptionInfoPB* encryption_info);
} // namespace master
} // namespace yb
