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

#include "yb/rocksdb/db/db_test_util.h"

#include "yb/encryption/header_manager.h"
#include "yb/encryption/header_manager_impl.h"

#include "yb/rocksdb/env.h"

#include "yb/rocksutil/rocksdb_encrypted_file_factory.h"
#include "yb/rocksutil/yb_rocksdb_logger.h"

#include "yb/util/compare_util.h"
#include "yb/util/random_util.h"
#include "yb/util/size_literals.h"
#include "yb/util/status_format.h"

DECLARE_uint64(rocksdb_iterator_sequential_disk_reads_factor);
DECLARE_uint64(rocksdb_iterator_sequential_disk_reads_for_auto_readahead);
DECLARE_uint64(rocksdb_iterator_init_readahead_size);
DECLARE_uint64(rocksdb_iterator_max_readahead_size);
DECLARE_bool(TEST_rocksdb_record_readahead_stats_only_for_data_blocks);

using namespace std::literals;

namespace rocksdb {

struct ReadaheadStats {
  void AddReadaheadCall(size_t bytes_read) {
    ++readahead_calls;
    readahead_bytes_read += bytes_read;
  }

  void IncreaseWindowAndAddReadaheadCall(size_t* readahead_size) {
    *readahead_size =
        std::min<size_t>(*readahead_size * 2, FLAGS_rocksdb_iterator_max_readahead_size);
    ++readahead_calls;
    readahead_bytes_read += *readahead_size;
  }

  void AddReadaheadReset(size_t* readahead_size) {
    LOG(INFO) << "Expecting reset of readahead";
    *readahead_size = FLAGS_rocksdb_iterator_init_readahead_size;
    ++readahead_reset;
  }

  std::string ToString() const {
    return YB_STRUCT_TO_STRING(readahead_calls, readahead_bytes_read, readahead_reset);
  }

  uint64_t readahead_calls = 0;
  uint64_t readahead_bytes_read = 0;
  uint64_t readahead_reset = 0;
};

inline bool operator==(const ReadaheadStats& lhs, const ReadaheadStats& rhs) {
  return YB_STRUCT_EQUALS(readahead_calls, readahead_bytes_read, readahead_reset);
}

class TestRandomAccessFile;

class TestFileFactory : public RocksDBFileFactoryWrapper {
 public:
  explicit TestFileFactory(RocksDBFileFactory* target) : RocksDBFileFactoryWrapper(target) {}

  Status NewRandomAccessFile(
      const std::string& f, std::unique_ptr<RandomAccessFile>* r,
      const EnvOptions& soptions) override;

  void OnRandomAccessFileDestroy(TestRandomAccessFile* file);

  TestRandomAccessFile* GetRandomAccessFile(const std::string& filename) {
    std::lock_guard<std::mutex> l(mutex_);
    auto it = random_access_files_.find(filename);
    if (it == random_access_files_.end()) {
      LOG(ERROR) << "Filenames in TestFileFactory:";
      for (auto file : random_access_files_) {
        LOG(ERROR) << file.first;
      }
      LOG(FATAL) << "No '" << filename << "' found in TestFileFactory";
    }
    return it->second;
  }

 private:
  std::mutex mutex_;
  std::unordered_map<std::string, TestRandomAccessFile*> random_access_files_;
};

class TestRandomAccessFile : public yb::RandomAccessFileWrapper {
 public:
  TestRandomAccessFile(std::unique_ptr<RandomAccessFile> target, TestFileFactory* file_factory)
      : RandomAccessFileWrapper(std::move(target)), file_factory_(file_factory) {}

  ~TestRandomAccessFile() {
    file_factory_->OnRandomAccessFileDestroy(this);
  }

  void ResetInfo() {
    read_count = 0;
    last_read_offset = 0;
    last_read_length = 0;
    readahead_count = 0;
    last_readahead_offset = 0;
    last_readahead_length = 0;
  }

  Status Read(uint64_t offset, size_t n, Slice* result, uint8_t* scratch) const override {
    auto s = target()->Read(offset, n, result, scratch);
    last_read_offset.store(offset - header_size);
    last_read_length.store(result->size());
    read_count.fetch_add(1);
    LOG(INFO) << "Disk read at: " << offset << " n: " << n << " filename: " << target()->filename();
    return s;
  }

  void Readahead(size_t offset, size_t length) override {
    LOG(INFO) << "Readahead call at: " << offset << " length: " << length
              << " filename: " << target()->filename();
    target()->Readahead(offset, length);
    readahead_count.fetch_add(1);
    last_readahead_offset.store(offset - header_size);
    last_readahead_length.store(length);
  }

  size_t GetReadaheadLimit() const {
    return last_readahead_offset + last_readahead_length;
  }

  size_t GetLastReadEnd() const {
    return last_read_offset + last_read_length;
  }

  TestFileFactory* file_factory_;
  std::atomic<uint64_t> header_size{0};
  mutable std::atomic<uint64_t> read_count;
  mutable std::atomic<uint64_t> last_read_offset;
  mutable std::atomic<size_t> last_read_length;
  mutable std::atomic<uint64_t> readahead_count;
  mutable std::atomic<size_t> last_readahead_offset;
  mutable std::atomic<size_t> last_readahead_length;
};

Status TestFileFactory::NewRandomAccessFile(
    const std::string& f, std::unique_ptr<RandomAccessFile>* r,
    const EnvOptions& soptions) {
  RETURN_NOT_OK(RocksDBFileFactoryWrapper::NewRandomAccessFile(f, r, soptions));
  auto* file = new TestRandomAccessFile(std::move(*r), this);
  r->reset(file);
  std::lock_guard<std::mutex> l(mutex_);
  random_access_files_[file->filename()] = file;
  return Status::OK();
}

void TestFileFactory::OnRandomAccessFileDestroy(TestRandomAccessFile* file) {
  std::lock_guard<std::mutex> l(mutex_);
  random_access_files_.erase(file->filename());
}

constexpr auto kMaxSequentialDiskReadsFactorForTests = 3;

class ReadaheadTest : public DBTestBase, public testing::WithParamInterface<bool> {
 public:
  ReadaheadTest() :
      DBTestBase("/readahead_test", GetParam()), rnd_(301),
      file_factory_(Env::DefaultFileFactory()) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_rocksdb_record_readahead_stats_only_for_data_blocks) =
        true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_iterator_init_readahead_size) = kBlockSize * 4;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_iterator_max_readahead_size) = kBlockSize * 32;

    num_keys_ = static_cast<int>(FLAGS_rocksdb_iterator_max_readahead_size * 10 / kValueSize);

    if (GetParam()) {
      test_env_ = yb::NewRocksDBEncryptedEnv(
          yb::encryption::DefaultHeaderManager(universe_key_manager_.get()), &file_factory_);
    } else {
      test_env_ = Env::NewRocksDBDefaultEnv(
          std::make_unique<RocksDBFileFactoryWrapper>(&file_factory_));
    }

    BlockBasedTableOptions table_options;
    table_options.block_size = kBlockSize;
    table_options.index_type = IndexType::kMultiLevelBinarySearch;
    table_options.index_block_size = kBlockSize;
    table_factory_.reset(new BlockBasedTableFactory(table_options));
  }

  ~ReadaheadTest() {
    // Close DB so we can destroy of test_env_.
    Close();
  }

  Options CurrentOptions() {
    Options options = DBTestBase::CurrentOptions();
    options.env = test_env_.get();
    options.compaction_style = kCompactionStyleNone;
    options.num_levels = 1;
    options.statistics = rocksdb::CreateDBStatisticsForTests();
    options.info_log = std::make_shared<yb::YBRocksDBLogger>(options.log_prefix);
    // Large enough to prevent auto-flush.
    options.write_buffer_size = 1024_MB;

    options.table_factory = table_factory_;

    return options;
  }

  Status WriteData() {
    for (int k = 0; k < num_keys_; ++k) {
      RETURN_NOT_OK(Put(Key(k), RandomString(&rnd_, kValueSize)));
    }
    RETURN_NOT_OK(Flush());

    auto live_files_meta = db_->GetLiveFilesMetaData();
    SCHECK_EQ(live_files_meta.size(), 1, InternalError, "Expected single SST file");
    sst_metadata_ = live_files_meta.front();

    TablePropertiesCollection props;
    RETURN_NOT_OK(db_->GetPropertiesOfAllTables(&props));
    SCHECK_EQ(props.size(), 1, InternalError, "Expected single SST file");
    sst_props_ = *props.begin()->second;

    avg_compressed_data_block_size_ = sst_props_.data_size / sst_props_.num_data_blocks;
    avg_compressed_row_size_ = sst_props_.data_size / num_keys_;
    avg_rows_per_block_ = num_keys_ / sst_props_.num_data_blocks;
    LOG(INFO) << "num_keys: " << num_keys_ << " num_data_blocks: " << sst_props_.num_data_blocks
              << " avg_compressed_row_size: " << avg_compressed_row_size_
              << " avg_compressed_data_block_size: " << avg_compressed_data_block_size_
              << " avg_rows_per_block: " << avg_rows_per_block_;
    return Status::OK();
  }

  Result<TestRandomAccessFile*> GetDataFile() {
    const auto path = sst_metadata_->DataFilePath();
    auto* file = file_factory_.GetRandomAccessFile(path);
    uint64_t logical_size;
    RETURN_NOT_OK(test_env_->GetFileSize(path, &logical_size));
    file->header_size = VERIFY_RESULT(file->Size()) - logical_size;
    SCHECK_EQ(file->header_size > 0, GetParam(), IllegalState, "Unexpected encryption header");
    return file;
  }

  void PurgeBlockCache() {
    auto* block_cache = table_factory_->table_options().block_cache.get();
    auto capacity = block_cache->GetCapacity();
    block_cache->SetCapacity(0);
    block_cache->SetCapacity(capacity);
    LOG(INFO) << "Purged block cache";
  }

  ReadaheadStats GetReadaheadStats() {
    auto* stats = last_options_.statistics.get();
    return ReadaheadStats {
      .readahead_calls = stats->getTickerCount(Tickers::READAHEAD_CALLS),
      .readahead_bytes_read = stats->getTickerCount(Tickers::READAHEAD_BYTES_READ),
      .readahead_reset = stats->getTickerCount(Tickers::READAHEAD_RESET),
    };
  }

  Status ExpectReadaheadStats(const ReadaheadStats& expected) {
    SCHECK_EQ(GetReadaheadStats(), expected, InternalError, "Unexpected stats");
    LOG(INFO) << "Readahead stats: " << expected.ToString();
    return Status::OK();
  }

  Status SeekToKey(const std::unique_ptr<Iterator>& iter, int key_idx) {
    LOG(INFO) << "Seeking to key_idx: " << key_idx;
    iter->Seek(Key(key_idx));
    SCHECK(VERIFY_RESULT(iter->CheckedValid()), InternalError, "Iterator is not valid");
    return Status::OK();
  }

  // Returns true if reached end of readahead window and false if reached end of data.
  Result<bool> ReadOneKeyPerBlockUntilOutOfReadaheadWindow(
      const std::unique_ptr<Iterator>& iter, TestRandomAccessFile* data_file,
      int* current_key_idx) {
    auto stats = GetReadaheadStats();
    auto readahead_limit = data_file->GetReadaheadLimit();
    for(;;) {
      if (data_file->GetLastReadEnd() > readahead_limit) {
        break;
      }
      RETURN_NOT_OK(ExpectReadaheadStats(stats));
      *current_key_idx += avg_rows_per_block_;
      if (*current_key_idx >= num_keys_) {
        return false;
      }
      RETURN_NOT_OK(SeekToKey(iter, *current_key_idx));
    }
    return true;
  }

  static constexpr auto kBlockSize = 8_KB;
  static constexpr auto kValueSize = kBlockSize / 16;

  int num_keys_;

  Random rnd_;
  TestFileFactory file_factory_;
  std::unique_ptr<Env> test_env_;
  std::shared_ptr<BlockBasedTableFactory> table_factory_;

  std::optional<LiveFileMetaData> sst_metadata_;
  TableProperties sst_props_;
  size_t avg_compressed_data_block_size_;
  size_t avg_compressed_row_size_;
  int avg_rows_per_block_;
};

namespace {

void AddWholeFileReadaheads(size_t file_size, size_t* readahead_calls, size_t* readahead_bytes) {
  size_t readahead_size = FLAGS_rocksdb_iterator_init_readahead_size;
  for (;;) {
    ++*readahead_calls;
    *readahead_bytes += readahead_size;
    if (file_size <= readahead_size) {
      break;
    }
    file_size -= readahead_size;
    readahead_size =
        std::min<size_t>(readahead_size * 2, FLAGS_rocksdb_iterator_max_readahead_size);
  }
}

} // namespace

INSTANTIATE_TEST_CASE_P(EncryptionEnabled, ReadaheadTest, ::testing::Bool());

TEST_P(ReadaheadTest, SequentialScan) {
  Options options = CurrentOptions();
  Reopen(options);

  ASSERT_OK(WriteData());

  TestRandomAccessFile* data_file = ASSERT_RESULT(GetDataFile());

  for (auto seq_disk_reads_factor = 0;
       seq_disk_reads_factor < kMaxSequentialDiskReadsFactorForTests; ++seq_disk_reads_factor) {
    LOG(INFO) << "Setting FLAGS_rocksdb_iterator_sequential_disk_reads_factor = "
              << seq_disk_reads_factor;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_iterator_sequential_disk_reads_factor) =
        seq_disk_reads_factor;
    for (auto seq_disk_reads_for_readahead : {0, 1, 2, 3, 4, 5, 8, 16}) {
      LOG(INFO) << "Setting FLAGS_rocksdb_iterator_sequential_disk_reads_for_auto_readahead = "
                << seq_disk_reads_for_readahead;
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_iterator_sequential_disk_reads_for_auto_readahead) =
          seq_disk_reads_for_readahead;
      std::vector<bool> purge_block_cache_options = {true};
      if (seq_disk_reads_factor == 0) {
        // Scan is loading the whole file into block cache - test reading from block cache.
        purge_block_cache_options.push_back(false);
      }
      for (bool purge_block_cache : purge_block_cache_options) {
        if (purge_block_cache) {
          PurgeBlockCache();
        }

        auto* stats = options.statistics.get();
        stats->resetTickersForTest();
        data_file->ResetInfo();

        auto iter = std::unique_ptr<Iterator>(db_->NewIterator(ReadOptions()));
        int row_index = 0;
        for (iter->SeekToFirst(); ASSERT_RESULT(iter->CheckedValid());
             iter->Next(), ++row_index) {
          if ((seq_disk_reads_for_readahead > 1) &&
              std::cmp_equal(
                  row_index,
                  (seq_disk_reads_for_readahead - 1) * num_keys_ / sst_props_.num_data_blocks)) {
            LOG(INFO) << "num_keys: " << num_keys_
                      << " num_data_blocks: " << sst_props_.num_data_blocks
                      << " row_index: " << row_index;
            // We are about to reach seq_disk_reads_for_readahead disk reads. Should be no
            // readaheads till now.
            ASSERT_OK(ExpectReadaheadStats(ReadaheadStats()));
          }
          if (seq_disk_reads_factor > 0 && data_file->last_readahead_length > 0) {
            // Skipping data within readahead window shouldn't reset readahead.
            const auto jump_to_row_idx = std::min(
                num_keys_ - 1,
                yb::RandomUniformInt<int>(
                    row_index, static_cast<int>(
                                   (data_file->last_readahead_offset +
                                    data_file->last_readahead_length * seq_disk_reads_factor) /
                                   avg_compressed_row_size_) -
                                   1));
            if (jump_to_row_idx > row_index) {
              ASSERT_OK(SeekToKey(iter, row_index));
              row_index = jump_to_row_idx;
            }
          }
        }

        size_t expected_num_readaheads = 0;
        size_t expected_readahead_bytes_read = 0;
        if (seq_disk_reads_for_readahead > 0 && purge_block_cache) {
          const auto bytes_should_read_before_readahead =
              (seq_disk_reads_for_readahead - 1) * avg_compressed_data_block_size_;
          const auto data_size = sst_props_.data_size;
          if (data_size > bytes_should_read_before_readahead) {
            AddWholeFileReadaheads(
                data_size - bytes_should_read_before_readahead, &expected_num_readaheads,
                &expected_readahead_bytes_read);
          }
          LOG(INFO) << "data_size: " << data_size
                    << " bytes_should_read_before_readahead: " << bytes_should_read_before_readahead
                    << " expected_num_readaheads: " << expected_num_readaheads
                    << " expected_readahead_bytes_read: " << expected_readahead_bytes_read;
        } else {
          LOG(INFO) << "seq_disk_reads_for_readahead: " << seq_disk_reads_for_readahead
                    << " purge_block_cache: " << purge_block_cache
                    << " expected_num_readaheads: " << expected_num_readaheads
                    << " expected_readahead_bytes_read: " << expected_readahead_bytes_read;
        }

        const auto num_readaheads = stats->getTickerCount(Tickers::READAHEAD_CALLS);
        const auto readahead_bytes_read = stats->getTickerCount(Tickers::READAHEAD_BYTES_READ);

        ASSERT_EQ(data_file->readahead_count.load(), num_readaheads);

        if (seq_disk_reads_factor <= 1) {
          // If seq_disk_reads_factor > 1, we can have less readahead calls because of skipping
          // more data than was read ahead.
          ASSERT_GE(num_readaheads, expected_num_readaheads);
          ASSERT_GE(readahead_bytes_read, expected_readahead_bytes_read);
        }

        // We can readahead more in reality due to blocks located on readahead window boundary.
        ASSERT_LE(num_readaheads, expected_num_readaheads * 1.1);
        ASSERT_LE(
            readahead_bytes_read,
            expected_readahead_bytes_read + (num_readaheads - expected_num_readaheads) *
                                                FLAGS_rocksdb_iterator_max_readahead_size);

        ASSERT_EQ(stats->getTickerCount(Tickers::READAHEAD_RESET), 0);
      }
    }
  }
}

TEST_P(ReadaheadTest, MixedReadsWith1SeqDiskReadsForReadahead) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_iterator_sequential_disk_reads_for_auto_readahead) = 1;

  Options options = CurrentOptions();
  Reopen(options);

  ASSERT_OK(WriteData());

  for (auto seq_disk_reads_factor = 0;
       seq_disk_reads_factor < kMaxSequentialDiskReadsFactorForTests; ++seq_disk_reads_factor) {
    LOG(INFO) << "Setting FLAGS_rocksdb_iterator_sequential_disk_reads_factor = "
              << seq_disk_reads_factor;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_iterator_sequential_disk_reads_factor) =
        seq_disk_reads_factor;

    PurgeBlockCache();

    auto* stats = options.statistics.get();
    stats->resetTickersForTest();

    TestRandomAccessFile* data_file = ASSERT_RESULT(GetDataFile());

    auto iter = std::unique_ptr<Iterator>(db_->NewIterator(ReadOptions()));

    size_t expected_readahead_size = FLAGS_rocksdb_iterator_init_readahead_size;
    ReadaheadStats expected_stats;

    int current_key_idx = 0;
    ASSERT_OK(SeekToKey(iter, current_key_idx));

    expected_stats.AddReadaheadCall(expected_readahead_size);
    ASSERT_OK(ExpectReadaheadStats(expected_stats));

    ASSERT_OK(ReadOneKeyPerBlockUntilOutOfReadaheadWindow(iter, data_file, &current_key_idx));

    expected_stats.IncreaseWindowAndAddReadaheadCall(&expected_readahead_size);
    ASSERT_OK(ExpectReadaheadStats(expected_stats));

    ASSERT_OK(ReadOneKeyPerBlockUntilOutOfReadaheadWindow(iter, data_file, &current_key_idx));

    expected_stats.IncreaseWindowAndAddReadaheadCall(&expected_readahead_size);
    ASSERT_OK(ExpectReadaheadStats(expected_stats));

    constexpr auto kBlocksToJump = 4;

    // Jump forward.
    current_key_idx += kBlocksToJump * avg_rows_per_block_ + data_file->last_readahead_length * 2 *
                                                                 seq_disk_reads_factor /
                                                                 avg_compressed_row_size_;
    ASSERT_OK(SeekToKey(iter, current_key_idx));

    expected_stats.AddReadaheadReset(&expected_readahead_size);
    expected_stats.AddReadaheadCall(expected_readahead_size);
    ASSERT_OK(ExpectReadaheadStats(expected_stats));

    ASSERT_OK(ReadOneKeyPerBlockUntilOutOfReadaheadWindow(iter, data_file, &current_key_idx));
    expected_stats.IncreaseWindowAndAddReadaheadCall(&expected_readahead_size);
    ASSERT_OK(ExpectReadaheadStats(expected_stats));

    // Jump backward.
    current_key_idx -= kBlocksToJump * avg_rows_per_block_;
    ASSERT_OK(SeekToKey(iter, current_key_idx));

    // No disk reads, served from block cache but still should reset readahead.
    expected_stats.AddReadaheadReset(&expected_readahead_size);
    ASSERT_OK(ExpectReadaheadStats(expected_stats));

    // Read next blocks, served from block cache, no disk reads => no readahead.
    for (int i = 0; i < kBlocksToJump; ++i) {
      current_key_idx += avg_rows_per_block_;
      ASSERT_OK(SeekToKey(iter, current_key_idx));
      ASSERT_OK(ExpectReadaheadStats(expected_stats));
    }

    PurgeBlockCache();

    // Read next block after purging block cache, should do readahead.
    current_key_idx += avg_rows_per_block_ + 1;
    ASSERT_OK(SeekToKey(iter, current_key_idx));
    expected_stats.AddReadaheadCall(expected_readahead_size);
    ASSERT_OK(ExpectReadaheadStats(expected_stats));

    ASSERT_OK(ReadOneKeyPerBlockUntilOutOfReadaheadWindow(iter, data_file, &current_key_idx));
    expected_stats.IncreaseWindowAndAddReadaheadCall(&expected_readahead_size);
    ASSERT_OK(ExpectReadaheadStats(expected_stats));
  }
}

TEST_P(ReadaheadTest, MixedReads) {
  constexpr auto kNumRandomSeeks = 200;

  Options options = CurrentOptions();
  Reopen(options);

  ASSERT_OK(WriteData());

  TestRandomAccessFile* data_file = ASSERT_RESULT(GetDataFile());

  for (auto seq_disk_reads_factor = 0;
       seq_disk_reads_factor < kMaxSequentialDiskReadsFactorForTests; ++seq_disk_reads_factor) {
    LOG(INFO) << "Setting FLAGS_rocksdb_iterator_sequential_disk_reads_factor = "
              << seq_disk_reads_factor;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_iterator_sequential_disk_reads_factor) =
        seq_disk_reads_factor;
    for (auto seq_disk_reads_for_readahead : {2, 3, 4, 5, 8, 16}) {
      LOG(INFO) << "Setting FLAGS_rocksdb_iterator_sequential_disk_reads_for_auto_readahead = "
                << seq_disk_reads_for_readahead;
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_iterator_sequential_disk_reads_for_auto_readahead) =
          seq_disk_reads_for_readahead;
      PurgeBlockCache();

      auto* stats = options.statistics.get();
      stats->resetTickersForTest();

      auto iter = std::unique_ptr<Iterator>(db_->NewIterator(ReadOptions()));

      size_t expected_readahead_size = FLAGS_rocksdb_iterator_init_readahead_size;
      ReadaheadStats expected_stats;

      int current_key_idx = -1;
      auto prev_num_disk_reads = data_file->read_count.load();
      for (int random_seek_iter = 0; random_seek_iter < kNumRandomSeeks; ++random_seek_iter) {
        // Seek to another random block (and not the next one, also make sure to skip
        // seq_disk_reads_factor * readahead window size).
        const auto prev_key_idx = current_key_idx;
        do {
          current_key_idx = rnd_.Uniform(num_keys_);
        } while (prev_key_idx >= 0 && current_key_idx >= prev_key_idx - avg_rows_per_block_ &&
                 std::cmp_less_equal(
                     current_key_idx, prev_key_idx + 2 * avg_rows_per_block_ +
                                          data_file->last_readahead_length * 2 *
                                              seq_disk_reads_factor / avg_compressed_row_size_));

        auto num_disk_reads = data_file->read_count.load();
        LOG(INFO) << "Disk read count: " << num_disk_reads
                  << ". Moving to random key: " << current_key_idx;
        if (num_disk_reads > prev_num_disk_reads) {
          expected_stats.AddReadaheadReset(&expected_readahead_size);
          prev_num_disk_reads = num_disk_reads;
        }

        for (; current_key_idx < num_keys_; current_key_idx += avg_rows_per_block_) {
          ASSERT_OK(SeekToKey(iter, current_key_idx));
          LOG(INFO) << "Disk read count: " << data_file->read_count;

          // No readahead until Nth seq disk reads.
          if (data_file->read_count == num_disk_reads + seq_disk_reads_for_readahead) {
            expected_stats.AddReadaheadCall(expected_readahead_size);
            ASSERT_OK(ExpectReadaheadStats(expected_stats));
            break;
          }
          ASSERT_OK(ExpectReadaheadStats(expected_stats));
        }

        for (int readahead_window_iter = 0; readahead_window_iter < 2; ++readahead_window_iter) {
          num_disk_reads = data_file->read_count.load();
          if (!ASSERT_RESULT(
                  ReadOneKeyPerBlockUntilOutOfReadaheadWindow(iter, data_file, &current_key_idx))) {
            continue;
          }
          if (data_file->read_count > num_disk_reads) {
            expected_stats.IncreaseWindowAndAddReadaheadCall(&expected_readahead_size);
          }
          ASSERT_OK(ExpectReadaheadStats(expected_stats));
        }
      }
    }
  }
}

}  // namespace rocksdb

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  google::ParseCommandLineFlags(&argc, &argv, /* remove_flags = */ true);
  return RUN_ALL_TESTS();
}
