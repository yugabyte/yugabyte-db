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

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "yb/encryption/encrypted_file_factory.h"
#include "yb/encryption/encryption_util.h"
#include "yb/encryption/header_manager.h"
#include "yb/encryption/header_manager_impl.h"
#include "yb/encryption/universe_key_manager.h"

#include "yb/util/env.h"
#include "yb/util/path_util.h"
#include "yb/util/result.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_util.h"

using testing::UnorderedElementsAre;

namespace yb::encryption {

class UniverseKeyManagerTest : public YBTest {
 protected:
  void AddKey(const UniverseKeyId& key_id) {
    auto params = ASSERT_RESULT(EncryptionParams::NewEncryptionParams(
        ENCRYPTION_ALGORITHM_AES_256_CTR));
    EncryptionParamsPB params_pb;
    params->ToEncryptionParamsPB(&params_pb);
    (*registry_.mutable_universe_keys())[key_id] = params_pb;
    registry_.set_latest_version_id(key_id);
    registry_.set_encryption_enabled(true);
    manager_.SetUniverseKeyRegistry(registry_);
  }

  void SetEncryptionEnabled(bool enabled) {
    registry_.set_encryption_enabled(enabled);
    manager_.SetUniverseKeyRegistry(registry_);
  }

  Result<std::vector<UniverseKeyId>> KeysForNewFilesNow() {
    RETURN_NOT_OK(manager_.StartRecordingKeysForNewFiles());
    return manager_.StopRecordingKeysForNewFiles();
  }

  UniverseKeyRegistryPB registry_;
  UniverseKeyManager manager_;
};

TEST_F(UniverseKeyManagerTest, RecordsPinnedKeys) {
  ASSERT_NO_FATALS(AddKey("key1"));
  ASSERT_THAT(ASSERT_RESULT(KeysForNewFilesNow()), UnorderedElementsAre("key1"));

  std::optional<UniverseKeyPin> pin1a(std::in_place);
  std::optional<UniverseKeyPin> pin1b(std::in_place);
  ASSERT_EQ(ASSERT_RESULT(manager_.GetLatestUniverseParams(&*pin1a)).version_id, "key1");
  ASSERT_EQ(ASSERT_RESULT(manager_.GetLatestUniverseParams(&*pin1b)).version_id, "key1");

  // A rotation does not drop key1 while a file under it is open.
  ASSERT_NO_FATALS(AddKey("key2"));
  ASSERT_THAT(ASSERT_RESULT(KeysForNewFilesNow()), UnorderedElementsAre("key1", "key2"));
  pin1a.reset();
  ASSERT_THAT(ASSERT_RESULT(KeysForNewFilesNow()), UnorderedElementsAre("key1", "key2"));
  pin1b.reset();
  ASSERT_THAT(ASSERT_RESULT(KeysForNewFilesNow()), UnorderedElementsAre("key2"));
}

TEST_F(UniverseKeyManagerTest, RecordsEveryLatestKeyWhileRecording) {
  ASSERT_NO_FATALS(AddKey("key0"));
  ASSERT_OK(manager_.StartRecordingKeysForNewFiles());
  // A tserver behind on the registry can get several keys during one walk.
  ASSERT_NO_FATALS(AddKey("key1"));
  ASSERT_NO_FATALS(AddKey("key2"));
  ASSERT_THAT(
      manager_.StopRecordingKeysForNewFiles(), UnorderedElementsAre("key0", "key1", "key2"));
  ASSERT_THAT(ASSERT_RESULT(KeysForNewFilesNow()), UnorderedElementsAre("key2"));
}

TEST_F(UniverseKeyManagerTest, RecordsKeyPinnedWhileRecording) {
  ASSERT_NO_FATALS(AddKey("key1"));
  ASSERT_NO_FATALS(SetEncryptionEnabled(false));
  ASSERT_OK(manager_.StartRecordingKeysForNewFiles());
  {
    // A writer that saw encryption enabled before it was disabled still pins and uses key1.
    UniverseKeyPin pin;
    ASSERT_OK(manager_.GetLatestUniverseParams(&pin));
  }
  ASSERT_THAT(manager_.StopRecordingKeysForNewFiles(), UnorderedElementsAre("key1"));
  ASSERT_TRUE(ASSERT_RESULT(KeysForNewFilesNow()).empty());
}

TEST_F(UniverseKeyManagerTest, RecordingRequiresRegistryAndDoesNotOverlap) {
  ASSERT_NOK(manager_.StartRecordingKeysForNewFiles());
  ASSERT_NO_FATALS(AddKey("key1"));
  ASSERT_OK(manager_.StartRecordingKeysForNewFiles());
  ASSERT_NOK(manager_.StartRecordingKeysForNewFiles());
  ASSERT_THAT(manager_.StopRecordingKeysForNewFiles(), UnorderedElementsAre("key1"));
}

TEST_F(UniverseKeyManagerTest, OpenWritableFilePinsKey) {
  ASSERT_NO_FATALS(AddKey("key1"));
  auto env = NewEncryptedEnv(DefaultHeaderManager(&manager_));
  std::unique_ptr<WritableFile> file;
  std::string path;
  ASSERT_OK(env->NewTempWritableFile(
      WritableFileOptions(), JoinPathSegments(GetTestDataDirectory(), "fXXXXXX"), &path, &file));

  // The header may still be buffered, so the key stays recorded until the file is gone.
  ASSERT_NO_FATALS(AddKey("key2"));
  ASSERT_THAT(ASSERT_RESULT(KeysForNewFilesNow()), UnorderedElementsAre("key1", "key2"));
  ASSERT_OK(file->Close());
  file.reset();
  ASSERT_THAT(ASSERT_RESULT(KeysForNewFilesNow()), UnorderedElementsAre("key2"));
}

TEST_F(UniverseKeyManagerTest, PinOutlivesManager) {
  ASSERT_NO_FATALS(AddKey("key1"));
  auto manager = std::make_unique<UniverseKeyManager>();
  manager->SetUniverseKeyRegistry(registry_);
  UniverseKeyPin pin;
  ASSERT_OK(manager->GetLatestUniverseParams(&pin));
  // At tserver shutdown, an open WAL segment is destroyed after the manager.
  manager.reset();
}

TEST_F(UniverseKeyManagerTest, NoKeysForNewFilesWhenDisabled) {
  ASSERT_NO_FATALS(AddKey("key1"));
  ASSERT_NO_FATALS(SetEncryptionEnabled(false));
  ASSERT_TRUE(ASSERT_RESULT(KeysForNewFilesNow()).empty());
}

TEST_F(UniverseKeyManagerTest, HasStaleUniverseKeys) {
  // Tablet open reads no file headers unless this is true.
  ASSERT_NOK(manager_.HasStaleUniverseKeys());
  manager_.SetUniverseKeyRegistry(registry_);
  ASSERT_FALSE(ASSERT_RESULT(manager_.HasStaleUniverseKeys()));

  ASSERT_NO_FATALS(AddKey("key1"));
  ASSERT_FALSE(ASSERT_RESULT(manager_.HasStaleUniverseKeys()));
  ASSERT_NO_FATALS(AddKey("key2"));
  ASSERT_TRUE(ASSERT_RESULT(manager_.HasStaleUniverseKeys()));

  // A prune that leaves only the latest key.
  registry_.mutable_universe_keys()->erase("key1");
  manager_.SetUniverseKeyRegistry(registry_);
  ASSERT_FALSE(ASSERT_RESULT(manager_.HasStaleUniverseKeys()));

  ASSERT_NO_FATALS(SetEncryptionEnabled(false));
  ASSERT_TRUE(ASSERT_RESULT(manager_.HasStaleUniverseKeys()));
}

}  // namespace yb::encryption
