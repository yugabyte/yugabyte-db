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

#include "yb/master/universe_key_registry_service.h"

#include "yb/encryption/encryption_util.h"
#include "yb/encryption/encryption.pb.h"

#include "yb/master/catalog_entity_info.pb.h"

#include "yb/util/flags.h"
#include "yb/util/pb_util.h"
#include "yb/util/random_util.h"
#include "yb/util/status_format.h"

#include "yb/gutil/endian.h"

using std::string;

namespace yb {
namespace master {

Result<std::string> DecryptUniverseKeyRegistry(const Slice& s, const Slice& universe_key) {
  string output;
  output.resize(s.size());
  auto encryption_params = VERIFY_RESULT(encryption::EncryptionParams::FromSlice(universe_key));
  auto stream = VERIFY_RESULT(
      encryption::BlockAccessCipherStream::FromEncryptionParams(std::move(encryption_params)));
  RETURN_NOT_OK(stream->Decrypt(0, s, &output[0]));
  return output;
}

Result<std::string> EncryptUniverseKeyRegistry(const Slice& s, const Slice& universe_key) {
  return DecryptUniverseKeyRegistry(s, universe_key);
}

Status RotateUniverseKey(const Slice& old_universe_key,
                         const Slice& new_universe_key,
                         const encryption::UniverseKeyId& new_key_version_id,
                         bool enable,
                         EncryptionInfoPB* encryption_info) {
  bool prev_enabled = encryption_info->encryption_enabled();

  LOG(INFO) << Format("RotateUniverseKey: prev_enabled: $0, enable: $1, new_key_version_id: $2",
                      prev_enabled, enable, new_key_version_id);

  if (!prev_enabled && !enable) {
    return STATUS(InvalidArgument, "Cannot disable encryption for an already plaintext cluster.");
  }

  Slice registry_decrypted(encryption_info->universe_key_registry_encoded());
  string decrypted_registry;
  if (prev_enabled) {
    // The registry is encrypted, decrypt it and set registry_encoded_decrypted to the newly
    // decrypted registry.
    LOG_IF(DFATAL, old_universe_key.empty());
    decrypted_registry = VERIFY_RESULT(DecryptUniverseKeyRegistry(
        registry_decrypted, old_universe_key));
    registry_decrypted = Slice(decrypted_registry);
  }

  // Decode the registry.
  auto universe_key_registry =
      VERIFY_RESULT(pb_util::ParseFromSlice<encryption::UniverseKeyRegistryPB>(registry_decrypted));
  universe_key_registry.set_encryption_enabled(enable);
  faststring encoded;
  Slice registry_for_flush;
  string encrypted;
  if (!enable) {
    RETURN_NOT_OK(pb_util::SerializeToString(universe_key_registry, &encoded));
    registry_for_flush = Slice(encoded);
  } else {
    LOG_IF(DFATAL, new_universe_key.empty());
    // Only a universe that never had a universe key gets the new-universe algorithm; a universe
    // that enabled encryption at rest before keeps its algorithm until an operator changes it,
    // even if remove_universe_keys has since removed every key.
    if (universe_key_registry.universe_keys().empty() &&
        !universe_key_registry.has_encryption_algorithm()) {
      universe_key_registry.set_encryption_algorithm(
          VERIFY_RESULT(encryption::NewUniverseEncryptionAlgorithm()));
    }
    auto params = VERIFY_RESULT(encryption::EncryptionParams::FromSlice(new_universe_key));
    encryption::EncryptionParamsPB params_pb;
    params->ToEncryptionParamsPB(&params_pb);
    (*universe_key_registry.mutable_universe_keys())[new_key_version_id] = params_pb;
    universe_key_registry.set_latest_version_id(new_key_version_id);
    RETURN_NOT_OK(pb_util::SerializeToString(universe_key_registry, &encoded));

    encrypted = VERIFY_RESULT(EncryptUniverseKeyRegistry(Slice(encoded), new_universe_key));
    registry_for_flush = Slice(encrypted);
  }

  encryption_info->set_encryption_enabled(enable);
  encryption_info->set_universe_key_registry_encoded(
      registry_for_flush.data(), registry_for_flush.size());
  encryption_info->set_latest_version_id(new_key_version_id);

  return Status::OK();
}

Status SetEncryptionAlgorithm(
    const Slice& universe_key, encryption::EncryptionAlgorithmPB algorithm,
    EncryptionInfoPB* encryption_info) {
  RETURN_NOT_OK(encryption::DataKeySize(algorithm));
  auto decrypted = VERIFY_RESULT(DecryptUniverseKeyRegistry(
      encryption_info->universe_key_registry_encoded(), universe_key));
  auto registry = VERIFY_RESULT(
      pb_util::ParseFromSlice<encryption::UniverseKeyRegistryPB>(Slice(decrypted)));
  LOG(INFO) << Format("Changing the encryption algorithm for new files from $0 to $1",
                      encryption::EncryptionAlgorithmName(registry.encryption_algorithm()),
                      encryption::EncryptionAlgorithmName(algorithm));
  registry.set_encryption_algorithm(algorithm);

  faststring encoded;
  RETURN_NOT_OK(pb_util::SerializeToString(registry, &encoded));
  auto encrypted = VERIFY_RESULT(EncryptUniverseKeyRegistry(Slice(encoded), universe_key));
  encryption_info->set_universe_key_registry_encoded(encrypted.data(), encrypted.size());
  return Status::OK();
}

Result<encryption::UniverseKeyRegistryPB> ParseUniverseKeyRegistry(
    const Slice& universe_key, const EncryptionInfoPB& encryption_info) {
  std::string decrypted;
  Slice registry_slice(encryption_info.universe_key_registry_encoded());
  if (encryption_info.encryption_enabled()) {
    decrypted = VERIFY_RESULT(DecryptUniverseKeyRegistry(registry_slice, universe_key));
    registry_slice = Slice(decrypted);
  }
  return pb_util::ParseFromSlice<encryption::UniverseKeyRegistryPB>(registry_slice);
}

Status RemoveUniverseKeys(
    const Slice& universe_key, const std::set<std::string>& key_ids,
    EncryptionInfoPB* encryption_info) {
  SCHECK(!key_ids.empty(), InvalidArgument, "No universe key to remove given");
  const bool enabled = encryption_info->encryption_enabled();
  auto registry = VERIFY_RESULT(ParseUniverseKeyRegistry(universe_key, *encryption_info));
  for (const auto& key_id : key_ids) {
    SCHECK(registry.universe_keys().contains(key_id), NotFound,
           "Universe key $0 is not in the registry", key_id);
    SCHECK(!enabled || key_id != registry.latest_version_id(), InvalidArgument,
           "Universe key $0 is the latest key, which new files are encrypted with", key_id);
  }

  for (const auto& key_id : key_ids) {
    registry.mutable_universe_keys()->erase(key_id);
    if (key_id == registry.latest_version_id()) {
      // Only reachable with encryption disabled. Enabling it again rotates in a new key.
      registry.clear_latest_version_id();
      encryption_info->clear_latest_version_id();
    }
  }
  LOG(INFO) << Format("Removed universe keys $0; $1 remain", key_ids,
                      registry.universe_keys().size());

  faststring encoded;
  RETURN_NOT_OK(pb_util::SerializeToString(registry, &encoded));
  if (enabled) {
    auto encrypted = VERIFY_RESULT(EncryptUniverseKeyRegistry(Slice(encoded), universe_key));
    encryption_info->set_universe_key_registry_encoded(encrypted.data(), encrypted.size());
  } else {
    encryption_info->set_universe_key_registry_encoded(encoded.data(), encoded.size());
  }
  return Status::OK();
}

} // namespace master
} // namespace yb
