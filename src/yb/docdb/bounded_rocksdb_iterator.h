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

#include <stdint.h>

#include <string>
#include <vector>

#include "yb/docdb/docdb_fwd.h"

#include "yb/rocksdb/iterator.h"
#include "yb/rocksdb/options.h"

namespace yb::docdb {

class BoundedRocksDbIterator final : public rocksdb::Iterator {
 public:
  BoundedRocksDbIterator() = default;

  BoundedRocksDbIterator(
      rocksdb::DB* rocksdb, const rocksdb::ReadOptions& read_opts, const KeyBounds* key_bounds);

  BoundedRocksDbIterator(const BoundedRocksDbIterator& other) = delete;
  void operator=(const BoundedRocksDbIterator& other) = delete;

  BoundedRocksDbIterator(BoundedRocksDbIterator&&) = default;
  BoundedRocksDbIterator& operator=(BoundedRocksDbIterator&&) = default;

  bool Initialized() const { return iterator_ != nullptr; }

  const rocksdb::KeyValueEntry& Entry() const override;

  const rocksdb::KeyValueEntry& SeekToFirst() override;

  const rocksdb::KeyValueEntry& SeekToLast() override;

  const rocksdb::KeyValueEntry& Seek(Slice target) override;

  const rocksdb::KeyValueEntry& Next() override;

  const rocksdb::KeyValueEntry& Prev() override;

  Status status() const override;

  Status GetProperty(std::string prop_name, std::string* prop) override {
    return iterator_->GetProperty(prop_name, prop);
  }

  void RegisterCleanup(CleanupFunction function, void* arg1, void* arg2) {
    iterator_->RegisterCleanup(function, arg1, arg2);
  }

  void RevalidateAfterUpperBoundChange() override {
    iterator_->RevalidateAfterUpperBoundChange();
  }

  void Reset() {
    iterator_.reset();
  }

  void UseFastNext(bool value) override;

  // rocksdb::ReadOptions::filter_groups_mask. Only collected for an iterator that checks all bloom
  // filters in variable mode, else 0.
  rocksdb::FilterGroupsMask filter_groups_mask() const { return filter_groups_mask_; }

  const rocksdb::FilterPolicies& filter_policies() const override {
    return iterator_->filter_policies();
  }

  // See rocksdb::Iterator::UpdateFilterKey().
  void UpdateFilterKey(const UserKeyForFilter& key_for_filter, Slice seek_key);

  // For scans that pass the same key as before DocKeyPrefixFilter.<k>: the whole scan target,
  // without cutting it with UserKeyForFilter::Prefix(). Other code should use UserKeyForFilter.
  //
  // Should only be called if the iterator checks only bloom filters of
  // BloomFilterPolicyGroup::kUpToV3. Otherwise logs DFATAL and uses an empty key, which doesn't
  // exclude any SST files.
  void UpdateFilterKey(const UserKeyForUpToV3Filter& key_for_filter, Slice seek_key);

 private:
  // Private, so DocDB code can't pass a raw slice and has to use UserKeyForFilter.
  void UpdateFilterKey(Slice user_key_for_filter, Slice seek_key) override;

  const rocksdb::KeyValueEntry& FilterEntry(const rocksdb::KeyValueEntry& entry) const;
  Slice ClampToLowerKeyBound(Slice key) const;

  static std::unique_ptr<rocksdb::Iterator> NewIterator(
      rocksdb::DB* rocksdb, const rocksdb::ReadOptions& read_opts,
      rocksdb::FilterGroupsMask* filter_groups_mask);

  // Should be before iterator_, which is created with a pointer to it.
  rocksdb::FilterGroupsMask filter_groups_mask_ = 0;
  std::unique_ptr<rocksdb::Iterator> iterator_;
  const KeyBounds* key_bounds_ = nullptr;
  bool checks_all_filters_ = false;
};

} // namespace yb::docdb
