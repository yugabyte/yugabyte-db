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
#include <utility>
#include <vector>

#include "yb/util/logging.h"
#include <gtest/gtest.h>

#include "yb/encryption/encrypted_file.h"
#include "yb/encryption/encrypted_file_factory.h"
#include "yb/encryption/encryption_test_util.h"
#include "yb/encryption/encryption_util.h"
#include "yb/encryption/header_manager_mock_impl.h"

#include "yb/gutil/casts.h"

#include "yb/util/random_util.h"
#include "yb/util/status_fwd.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_util.h"

using std::string;

namespace yb {
namespace encryption {

constexpr uint32_t kDataSize = 1000;

namespace {

class RecordingRandomAccessFile : public RandomAccessFileWrapper {
 public:
  using Calls = std::vector<std::pair<size_t, size_t>>;

  RecordingRandomAccessFile(
      std::unique_ptr<RandomAccessFile> target, Calls* readahead_calls,
      Calls* invalidate_cache_calls)
      : RandomAccessFileWrapper(std::move(target)), readahead_calls_(readahead_calls),
        invalidate_cache_calls_(invalidate_cache_calls) {}

  void Readahead(size_t offset, size_t length) override {
    readahead_calls_->emplace_back(offset, length);
    RandomAccessFileWrapper::Readahead(offset, length);
  }

  Status InvalidateCache(size_t offset, size_t length) override {
    invalidate_cache_calls_->emplace_back(offset, length);
    return RandomAccessFileWrapper::InvalidateCache(offset, length);
  }

 private:
  Calls* readahead_calls_;
  Calls* invalidate_cache_calls_;
};

} // namespace

class TestEncryptedEnv : public YBTest {
 protected:
  static constexpr size_t kOffset = 100;
  static constexpr size_t kLength = 200;

  void OpenEncryptedFileOverRecordingFile() {
    auto header_manager = GetMockHeaderManager();
    HeaderManager* hm_ptr = header_manager.get();
    down_cast<HeaderManagerMockImpl*>(hm_ptr)->SetFileEncryption(true);

    env_ = NewEncryptedEnv(std::move(header_manager));
    auto bytes = RandomBytes(kDataSize);

    std::unique_ptr<WritableFile> writable_file;
    ASSERT_OK(env_->NewTempWritableFile(
        WritableFileOptions(), "test-fileXXXXXX", &fname_, &writable_file));
    ASSERT_OK(writable_file->Append(Slice(bytes.data(), kDataSize)));
    ASSERT_OK(writable_file->Close());

    std::unique_ptr<yb::RandomAccessFile> underlying;
    ASSERT_OK(Env::Default()->NewRandomAccessFile(fname_, &underlying));
    ASSERT_OK(EncryptedRandomAccessFile::Create(
        &file_, hm_ptr,
        std::make_unique<RecordingRandomAccessFile>(
            std::move(underlying), &readahead_calls_, &invalidate_cache_calls_)));
    header_size_ = file_->GetEncryptionHeaderSize();
    ASSERT_GT(header_size_, 0);
  }

  std::unique_ptr<Env> env_;
  string fname_;
  RecordingRandomAccessFile::Calls readahead_calls_;
  RecordingRandomAccessFile::Calls invalidate_cache_calls_;
  std::unique_ptr<yb::RandomAccessFile> file_;
  uint64_t header_size_ = 0;
};

TEST_F(TestEncryptedEnv, FileOps) {
  auto header_manager = GetMockHeaderManager();
  HeaderManager* hm_ptr = header_manager.get();

  auto env = NewEncryptedEnv(std::move(header_manager));
  auto fname_template = "test-fileXXXXXX";
  auto bytes = RandomBytes(kDataSize*2);
  Slice first_half_data(bytes.data(), kDataSize);
  Slice second_half_data(bytes.data()+kDataSize, kDataSize);
  Slice total_data(bytes.data(), kDataSize*2);

  for (bool encrypted : {false, true}) {
    down_cast<HeaderManagerMockImpl*>(hm_ptr)->SetFileEncryption(encrypted);

    string fname;
    std::unique_ptr<WritableFile> writable_file;
    ASSERT_OK(env->NewTempWritableFile(
        WritableFileOptions(), fname_template, &fname, &writable_file));
    TestWrites(writable_file.get(), first_half_data);

    std::unique_ptr<yb::RandomAccessFile> ra_file;
    ASSERT_OK(env->NewRandomAccessFile(fname, &ra_file));
    TestRandomAccessReads<uint8_t>(ra_file.get(), first_half_data);

    auto opt = WritableFileOptions();
    opt.mode = EnvWrapper::OPEN_EXISTING;
    opt.initial_offset = kDataSize;
    ASSERT_OK(env->NewWritableFile(opt, fname, &writable_file));
    ASSERT_OK(writable_file->Append(second_half_data));

    ASSERT_OK(env->NewRandomAccessFile(fname, &ra_file));
    TestRandomAccessReads<uint8_t>(ra_file.get(), total_data);

    ASSERT_OK(env->DeleteFile(fname));
  }
}

TEST_F(TestEncryptedEnv, Readahead) {
  ASSERT_NO_FATALS(OpenEncryptedFileOverRecordingFile());

  file_->Readahead(kOffset, kLength);
  ASSERT_EQ(readahead_calls_.size(), 1);
  ASSERT_EQ(readahead_calls_[0].first, kOffset + header_size_);
  ASSERT_EQ(readahead_calls_[0].second, kLength);

  ASSERT_OK(env_->DeleteFile(fname_));
}

TEST_F(TestEncryptedEnv, InvalidateCache) {
  ASSERT_NO_FATALS(OpenEncryptedFileOverRecordingFile());

  ASSERT_OK(file_->InvalidateCache(kOffset, kLength));
  ASSERT_EQ(invalidate_cache_calls_.size(), 1);
  ASSERT_EQ(invalidate_cache_calls_[0].first, kOffset + header_size_);
  ASSERT_EQ(invalidate_cache_calls_[0].second, kLength);

  ASSERT_OK(env_->DeleteFile(fname_));
}

} // namespace encryption
} // namespace yb
