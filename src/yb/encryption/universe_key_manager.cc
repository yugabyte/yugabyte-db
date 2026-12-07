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

#include "yb/encryption/universe_key_manager.h"

#include "yb/util/flags.h"
#include "yb/util/status_format.h"

#include "yb/util/debug-util.h"

namespace yb {
namespace encryption {

Result<std::unique_ptr<UniverseKeyManager>> UniverseKeyManager::FromKey(
    const std::string& key_id, const Slice& key_data) {
  auto universe_key_manager = std::make_unique<UniverseKeyManager>();
  UniverseKeyRegistryPB universe_key_registry;
  universe_key_registry.set_encryption_enabled(true);
  universe_key_registry.set_latest_version_id(key_id);
  auto encryption_params = VERIFY_RESULT(EncryptionParams::FromSlice(key_data));
  EncryptionParamsPB params_pb;
  encryption_params->ToEncryptionParamsPB(&params_pb);
  (*universe_key_registry.mutable_universe_keys())[key_id] = params_pb;
  universe_key_manager->SetUniverseKeyRegistry(universe_key_registry);
  return universe_key_manager;
}

void UniverseKeyManager::SetUniverseKeyRegistry(
    const UniverseKeyRegistryPB& universe_key_registry) {
  std::lock_guard l(mutex_);
  received_universe_key_registry_ = true;
  universe_key_registry_ = universe_key_registry;
  RecordLatestKeyForNewFiles();
}

void UniverseKeyManager::RecordLatestKeyForNewFiles() {
  const auto& latest = universe_key_registry_.latest_version_id();
  if (recorded_keys_for_new_files_ && universe_key_registry_.encryption_enabled() &&
      !latest.empty()) {
    recorded_keys_for_new_files_->insert(latest);
  }
}

Result<EncryptionParamsPtr> UniverseKeyManager::GetUniverseParamsWithVersion(
    const UniverseKeyId& version_id) {
  std::lock_guard l(mutex_);
  SCHECK(received_universe_key_registry_, IllegalState, "Universe key registry not received");
  auto universe_keys = universe_key_registry_.universe_keys();
  auto it = universe_keys.find(version_id);
  if (it == universe_keys.end()) {
    return STATUS_FORMAT(
        InvalidArgument, "Key with version number $0 does not exist", version_id);
  }
  return EncryptionParams::FromEncryptionParamsPB(it->second);
}

void UniverseKeyPins::Acquire(const UniverseKeyId& key_id) {
  std::lock_guard l(mutex_);
  ++counts_[key_id];
}

void UniverseKeyPins::Release(const UniverseKeyId& key_id) {
  std::lock_guard l(mutex_);
  auto it = counts_.find(key_id);
  CHECK(it != counts_.end()) << key_id;
  if (--it->second == 0) {
    counts_.erase(it);
  }
}

void UniverseKeyPins::AddPinnedKeysTo(std::set<UniverseKeyId>* keys) const {
  std::lock_guard l(mutex_);
  for (const auto& [key_id, _] : counts_) {
    keys->insert(key_id);
  }
}

UniverseKeyPin::~UniverseKeyPin() {
  if (pins_) {
    pins_->Release(key_id_);
  }
}

Result<UniverseKeyParams> UniverseKeyManager::GetLatestUniverseParams(UniverseKeyPin* pin) {
  std::lock_guard l(mutex_);
  SCHECK(received_universe_key_registry_, IllegalState, "Universe key registry not received");
  auto universe_keys = universe_key_registry_.universe_keys();
  const auto it = universe_keys.find(universe_key_registry_.latest_version_id());
  if (it == universe_keys.end()) {
    return STATUS(IllegalState, "Could not find a latest universe key.");
  }

  UniverseKeyParams universe_key_params;
  universe_key_params.version_id = it->first;
  universe_key_params.params = VERIFY_RESULT(EncryptionParams::FromEncryptionParamsPB(it->second));
  if (pin) {
    DCHECK(!pin->pins_);
    pins_->Acquire(it->first);
    pin->pins_ = pins_;
    pin->key_id_ = it->first;
    // CreateWritableFile checks that encryption is enabled before this, so the key may not have
    // been recorded as latest.
    if (recorded_keys_for_new_files_) {
      recorded_keys_for_new_files_->insert(it->first);
    }
  }
  return universe_key_params;
}

Status UniverseKeyManager::StartRecordingKeysForNewFiles() {
  std::lock_guard l(mutex_);
  SCHECK(received_universe_key_registry_, IllegalState, "Universe key registry not received");
  SCHECK(!recorded_keys_for_new_files_, IllegalState, "Already recording keys for new files");
  recorded_keys_for_new_files_.emplace();
  RecordLatestKeyForNewFiles();
  pins_->AddPinnedKeysTo(&*recorded_keys_for_new_files_);
  return Status::OK();
}

std::vector<UniverseKeyId> UniverseKeyManager::StopRecordingKeysForNewFiles() {
  std::lock_guard l(mutex_);
  if (!recorded_keys_for_new_files_) {
    return {};
  }
  std::vector<UniverseKeyId> result(
      recorded_keys_for_new_files_->begin(), recorded_keys_for_new_files_->end());
  recorded_keys_for_new_files_.reset();
  return result;
}

Result<EncryptionAlgorithmPB> UniverseKeyManager::GetEncryptionAlgorithm() {
  if (auto algorithm = EncryptionAlgorithmOverride()) {
    return *algorithm;
  }
  std::lock_guard l(mutex_);
  SCHECK(received_universe_key_registry_, IllegalState, "Universe key registry not received");
  return universe_key_registry_.encryption_algorithm();
}


Result<bool> UniverseKeyManager::IsEncryptionEnabled() {
  std::lock_guard l(mutex_);
  SCHECK(received_universe_key_registry_, IllegalState, "Universe key registry not received");
  return universe_key_registry_.encryption_enabled();
}

Result<bool> UniverseKeyManager::HasStaleUniverseKeys() {
  std::lock_guard l(mutex_);
  SCHECK(received_universe_key_registry_, IllegalState, "Universe key registry not received");
  const auto num_keys = universe_key_registry_.universe_keys().size();
  return universe_key_registry_.encryption_enabled() ? num_keys > 1 : num_keys > 0;
}

} // namespace encryption
} // namespace yb
