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

#include "yb/docdb/bounded_rocksdb_iterator.h"

#include "yb/docdb/docdb_rocksdb_util.h"
#include "yb/docdb/key_bounds.h"

#include "yb/rocksdb/db.h"

#include "yb/util/logging.h"

namespace yb::docdb {

BoundedRocksDbIterator::BoundedRocksDbIterator(
    rocksdb::DB* rocksdb, const rocksdb::ReadOptions& read_opts,
    const KeyBounds* key_bounds)
    : iterator_(NewIterator(rocksdb, read_opts, &filter_groups_mask_)), key_bounds_(key_bounds),
      checks_all_filters_(ChecksAllFilters(read_opts)) {
  CHECK_NOTNULL(key_bounds_);
  VLOG(3) << "key_bounds_ = " << AsString(key_bounds_);
}

std::unique_ptr<rocksdb::Iterator> BoundedRocksDbIterator::NewIterator(
    rocksdb::DB* rocksdb, const rocksdb::ReadOptions& read_opts,
    rocksdb::FilterGroupsMask* filter_groups_mask) {
  if (!read_opts.defer_iterator_filter || !ChecksAllFilters(read_opts)) {
    return std::unique_ptr<rocksdb::Iterator>(rocksdb->NewIterator(read_opts));
  }
  auto read_opts_with_mask = read_opts;
  read_opts_with_mask.filter_groups_mask = filter_groups_mask;
  return std::unique_ptr<rocksdb::Iterator>(rocksdb->NewIterator(read_opts_with_mask));
}

const rocksdb::KeyValueEntry& BoundedRocksDbIterator::SeekToFirst() {
  if (key_bounds_->lower.empty()) {
    return FilterEntry(iterator_->SeekToFirst());
  }

  return FilterEntry(iterator_->Seek(key_bounds_->lower));
}

const rocksdb::KeyValueEntry& BoundedRocksDbIterator::SeekToLast() {
  if (key_bounds_->upper.empty()) {
    return FilterEntry(iterator_->SeekToLast());
  }
  // This code path is only used for post-split tablets, particularly during reverse scan for
  // range-partitioned tables. The upper bound is exclusive, so seek to it and step back to the
  // previous entry to find the last in-bounds key. Covered by bounded_rocksdb_iterator-test.cc.
  const auto& entry = iterator_->Seek(key_bounds_->upper);
  if (entry) {
    return FilterEntry(iterator_->Prev());
  }
  if (iterator_->status().ok()) {
    return FilterEntry(iterator_->SeekToLast());
  }
  return entry;
}

const rocksdb::KeyValueEntry& BoundedRocksDbIterator::Seek(Slice target) {
  if (!key_bounds_->lower.empty() && target.compare(key_bounds_->lower) < 0) {
    return FilterEntry(iterator_->Seek(key_bounds_->lower));
  }

  if (!key_bounds_->upper.empty() && target.compare(key_bounds_->upper) > 0) {
    return FilterEntry(iterator_->Seek(key_bounds_->upper));
  }

  return FilterEntry(iterator_->Seek(target));
}

const rocksdb::KeyValueEntry& BoundedRocksDbIterator::Next() {
  return FilterEntry(iterator_->Next());
}

const rocksdb::KeyValueEntry& BoundedRocksDbIterator::Prev() {
  return FilterEntry(iterator_->Prev());
}

const rocksdb::KeyValueEntry& BoundedRocksDbIterator::Entry() const {
  return FilterEntry(iterator_->Entry());
}

const rocksdb::KeyValueEntry& BoundedRocksDbIterator::FilterEntry(
    const rocksdb::KeyValueEntry& entry) const {
  if (!entry) {
    return entry;
  }
  if (!key_bounds_->IsWithinBounds(entry.key)) {
    return rocksdb::KeyValueEntry::Invalid();
  }
  return entry;
}

Status BoundedRocksDbIterator::status() const {
  return iterator_->status();
}

void BoundedRocksDbIterator::UseFastNext(bool value) {
  iterator_->UseFastNext(value);
}

void BoundedRocksDbIterator::UpdateFilterKey(Slice user_key_for_filter, Slice seek_key) {
  // A split child may still contain parent keys below its lower bound until post-split compaction.
  // Adjust seek_key up to the lower bound (the same way as Seek does), otherwise Entry() may return
  // KeyValueEntry::Invalid(), which is treated as no more data by the caller. No upper bound clamp
  // is required: this method is used only for forward scans (the merging iterator reports a DFATAL
  // otherwise), where a key past the upper bound already means the end of data. Keep an empty
  // seek_key unchanged, since it is used only to update the filter, not to position files.
  iterator_->UpdateFilterKey(
      user_key_for_filter, seek_key.empty() ? seek_key : ClampToLowerKeyBound(seek_key));
}

void BoundedRocksDbIterator::UpdateFilterKey(
    const UserKeyForFilter& key_for_filter, Slice seek_key) {
  UpdateFilterKey(key_for_filter.AsSlice(), seek_key);
}

void BoundedRocksDbIterator::UpdateFilterKey(
    const UserKeyForUpToV3Filter& key_for_filter, Slice seek_key) {
  auto user_key = key_for_filter.AsSlice();
  if (checks_all_filters_) {
    YB_LOG_EVERY_N_SECS(DFATAL, 60)
        << "A user key only for bloom filters up to DocKeyV3Filter reached an iterator that checks "
        << "all bloom filters: " << user_key.ToDebugHexString();
    user_key = Slice();
  }
  UpdateFilterKey(user_key, seek_key);
}

Slice BoundedRocksDbIterator::ClampToLowerKeyBound(Slice key) const {
  if (!key_bounds_->lower.empty() && key.compare(key_bounds_->lower) < 0) {
    return key_bounds_->lower;
  }
  return key;
}

}  // namespace yb::docdb
