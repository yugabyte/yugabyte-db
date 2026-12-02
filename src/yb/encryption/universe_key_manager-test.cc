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

  UniverseKeyRegistryPB registry_;
  UniverseKeyManager manager_;
};

TEST_F(UniverseKeyManagerTest, PinnedKeysAreReportedForNewFiles) {
  ASSERT_NO_FATALS(AddKey("key1"));
  ASSERT_THAT(ASSERT_RESULT(manager_.GetUniverseKeysForNewFiles()), UnorderedElementsAre("key1"));

  std::optional<UniverseKeyPin> pin1a(std::in_place);
  std::optional<UniverseKeyPin> pin1b(std::in_place);
  ASSERT_EQ(ASSERT_RESULT(manager_.GetLatestUniverseParams(&*pin1a)).version_id, "key1");
  ASSERT_EQ(ASSERT_RESULT(manager_.GetLatestUniverseParams(&*pin1b)).version_id, "key1");
  ASSERT_THAT(ASSERT_RESULT(manager_.GetUniverseKeysForNewFiles()), UnorderedElementsAre("key1"));

  // A rotation does not drop key1 while a header under it is being written.
  ASSERT_NO_FATALS(AddKey("key2"));
  ASSERT_THAT(
      ASSERT_RESULT(manager_.GetUniverseKeysForNewFiles()), UnorderedElementsAre("key1", "key2"));

  pin1a.reset();
  ASSERT_THAT(
      ASSERT_RESULT(manager_.GetUniverseKeysForNewFiles()), UnorderedElementsAre("key1", "key2"));
  pin1b.reset();
  ASSERT_THAT(ASSERT_RESULT(manager_.GetUniverseKeysForNewFiles()), UnorderedElementsAre("key2"));

  // With encryption disabled, only pinned keys are reported.
  UniverseKeyPin pin2;
  ASSERT_OK(manager_.GetLatestUniverseParams(&pin2));
  registry_.set_encryption_enabled(false);
  manager_.SetUniverseKeyRegistry(registry_);
  ASSERT_THAT(ASSERT_RESULT(manager_.GetUniverseKeysForNewFiles()), UnorderedElementsAre("key2"));
}

TEST_F(UniverseKeyManagerTest, OpenWritableFilePinsKey) {
  ASSERT_NO_FATALS(AddKey("key1"));
  auto env = NewEncryptedEnv(DefaultHeaderManager(&manager_));
  std::unique_ptr<WritableFile> file;
  std::string path;
  ASSERT_OK(env->NewTempWritableFile(
      WritableFileOptions(), JoinPathSegments(GetTestDataDirectory(), "fXXXXXX"), &path, &file));

  // The header may still be buffered, so the key stays reported until the file is gone.
  ASSERT_NO_FATALS(AddKey("key2"));
  ASSERT_THAT(
      ASSERT_RESULT(manager_.GetUniverseKeysForNewFiles()), UnorderedElementsAre("key1", "key2"));
  ASSERT_OK(file->Close());
  file.reset();
  ASSERT_THAT(ASSERT_RESULT(manager_.GetUniverseKeysForNewFiles()), UnorderedElementsAre("key2"));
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
  registry_.set_encryption_enabled(false);
  manager_.SetUniverseKeyRegistry(registry_);
  ASSERT_TRUE(ASSERT_RESULT(manager_.GetUniverseKeysForNewFiles()).empty());
}

}  // namespace yb::encryption
