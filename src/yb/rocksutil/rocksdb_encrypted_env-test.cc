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

#include <string>
#include <vector>

#include <gmock/gmock.h>

#include "yb/gutil/casts.h"

#include "yb/rocksutil/rocksdb_encrypted_file_factory.h"

#include "yb/encryption/encryption_test_util.h"
#include "yb/encryption/encryption_util.h"
#include "yb/encryption/header_manager.h"
#include "yb/encryption/header_manager_impl.h"
#include "yb/encryption/header_manager_mock_impl.h"
#include "yb/encryption/universe_key_manager.h"

#include "yb/util/path_util.h"
#include "yb/util/random_util.h"
#include "yb/util/status_fwd.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_util.h"

namespace yb {

constexpr uint32_t kDataSize = 1000;

class TestRocksDBEncryptedEnv : public YBTest {};

TEST_F(TestRocksDBEncryptedEnv, FileOps) {
  auto header_manager = encryption::GetMockHeaderManager();
  encryption::HeaderManager* hm_ptr = header_manager.get();
  auto env = yb::NewRocksDBEncryptedEnv(std::move(header_manager));
  auto fname = "test-file";
  auto bytes = RandomBytes(kDataSize);
  Slice data(bytes.data(), bytes.size());

  for (bool encrypted : {false, true}) {
    down_cast<encryption::HeaderManagerMockImpl*>(hm_ptr)->SetFileEncryption(encrypted);

    std::unique_ptr<rocksdb::WritableFile> writable_file;
    ASSERT_OK(env->NewWritableFile(fname, &writable_file, rocksdb::EnvOptions()));
    encryption::TestWrites(writable_file.get(), data);

    std::unique_ptr<rocksdb::RandomAccessFile> ra_file;
    ASSERT_OK(env->NewRandomAccessFile(fname, &ra_file, rocksdb::EnvOptions()));
    encryption::TestRandomAccessReads<uint8_t>(ra_file.get(), data);

    std::unique_ptr<rocksdb::SequentialFile> s_file;
    ASSERT_OK(env->NewSequentialFile(fname, &s_file, rocksdb::EnvOptions()));
    encryption::TestSequentialReads<uint8_t>(s_file.get(), data);

    ASSERT_OK(env->DeleteFile(fname));
  }
}

namespace {

void SetLatestKey(
    const encryption::UniverseKeyId& key_id, encryption::UniverseKeyRegistryPB* registry,
    encryption::UniverseKeyManager* manager) {
  auto params = ASSERT_RESULT(encryption::EncryptionParams::NewEncryptionParams(
      encryption::ENCRYPTION_ALGORITHM_AES_256_CTR));
  encryption::EncryptionParamsPB params_pb;
  params->ToEncryptionParamsPB(&params_pb);
  (*registry->mutable_universe_keys())[key_id] = params_pb;
  registry->set_latest_version_id(key_id);
  registry->set_encryption_enabled(true);
  manager->SetUniverseKeyRegistry(*registry);
}

Result<std::vector<encryption::UniverseKeyId>> KeysForNewFilesNow(
    encryption::UniverseKeyManager* manager) {
  RETURN_NOT_OK(manager->StartRecordingKeysForNewFiles());
  return manager->StopRecordingKeysForNewFiles();
}

} // namespace

TEST_F(TestRocksDBEncryptedEnv, OpenWritableFilePinsKey) {
  encryption::UniverseKeyRegistryPB registry;
  encryption::UniverseKeyManager manager;
  ASSERT_NO_FATALS(SetLatestKey("key1", &registry, &manager));
  auto env = yb::NewRocksDBEncryptedEnv(encryption::DefaultHeaderManager(&manager));
  std::unique_ptr<rocksdb::WritableFile> file;
  ASSERT_OK(env->NewWritableFile(
      JoinPathSegments(GetTestDataDirectory(), "f"), &file, rocksdb::EnvOptions()));

  ASSERT_NO_FATALS(SetLatestKey("key2", &registry, &manager));
  ASSERT_THAT(
      ASSERT_RESULT(KeysForNewFilesNow(&manager)), testing::UnorderedElementsAre("key1", "key2"));
  ASSERT_OK(file->Close());
  file.reset();
  ASSERT_THAT(ASSERT_RESULT(KeysForNewFilesNow(&manager)), testing::UnorderedElementsAre("key2"));
}

} // namespace yb
