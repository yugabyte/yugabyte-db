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

#include <memory>

#include "yb/common/common_fwd.h"

#include "yb/docdb/docdb_fwd.h"

#include "yb/util/status_fwd.h"

namespace yb {

class Slice;

namespace docdb {

YB_DEFINE_ENUM(ReadKey, (kCurrent)(kNext));

class YQLRowwiseIteratorIf {
 public:
  typedef std::unique_ptr<YQLRowwiseIteratorIf> UniPtr;
  virtual ~YQLRowwiseIteratorIf() = default;

  //------------------------------------------------------------------------------------------------
  // Pure virtual API methods.
  //------------------------------------------------------------------------------------------------
  // Checks whether next row exists.
  Result<bool> FetchNext(
      qlexpr::QLTableRow* table_row,
      const dockv::ReaderProjection* projection = nullptr,
      qlexpr::QLTableRow* static_row = nullptr,
      const dockv::ReaderProjection* static_projection = nullptr) {
    return DoFetchNext(table_row, projection, static_row, static_projection);
  }

  virtual Result<bool> PgFetchNext(dockv::PgTableRow* table_row) = 0;

  // If restart is required returns restart hybrid time, based on iterated records.
  // Otherwise returns invalid hybrid time.
  virtual Result<ReadRestartData> GetReadRestartData() = 0;

  // Returns max seen hybrid time. Only used by tests for validation.
  virtual HybridTime TEST_MaxSeenHt();

  virtual std::string ToString() const = 0;

  //------------------------------------------------------------------------------------------------
  // Virtual API methods.
  // These methods are not applied to virtual/system table.
  //------------------------------------------------------------------------------------------------

  // Apache Cassandra Only: CQL supports static columns while all other intefaces do not.
  // Is the next row column to read a static column?
  virtual bool IsFetchedRowStatic() const {
    return false;
  }

  // Retrieves the next key to read after the iterator finishes for the given page.
  virtual Result<dockv::SubDocKey> GetSubDocKey(ReadKey read_key = ReadKey::kNext);

  // Returns the tuple id of the current tuple. See DocRowwiseIterator for details.
  virtual Slice GetTupleId() const;

  virtual Slice GetRowKey() const;

  // Seeks to the given tuple by its id. See DocRowwiseIterator for details.
  virtual void SeekTuple(
      Slice tuple_id, UpdateFilterKey update_filter_key = UpdateFilterKey::kTrue);

  // Seeks to the given tuple and limits the following fetches to it, until ClearTupleBound.
  virtual void SeekSingleTuple(Slice tuple_id) {
    SeekTuple(tuple_id);
  }

  virtual void ClearTupleBound() {}

  // Seeks to first record after specified doc_key_prefix. Also accepts RocksDB-shortened doc key
  // (which could have last byte incremented, see rocksdb::ShortenedIndexBuilder).
  // Requirement is that doc_key_prefix could not be in the middle of rocksdb records belonging
  // to the same DocDB row. Empty doc_key_prefix seeks to the start of the table. The iterator
  // becomes usable again even if a previous fetch has reached the end of the scan.
  virtual void SeekToDocKeyPrefix(Slice doc_key_prefix);

  // Limits the following fetches to keys before upper_bound, which has the same format as the
  // doc_key_prefix of SeekToDocKeyPrefix. Fetches do not scan past it, even when the keys after
  // it belong to rows that are not visible, e.g. deleted ones. The limit can only narrow the
  // scan's own upper bound, and an empty upper_bound restores that bound.
  virtual void SetUpperBound(Slice upper_bound);

  virtual Result<bool> FetchTuple(Slice tuple_id, qlexpr::QLTableRow* row);

 protected:
  virtual Result<bool> DoFetchNext(
      qlexpr::QLTableRow* table_row,
      const dockv::ReaderProjection* projection,
      qlexpr::QLTableRow* static_row,
      const dockv::ReaderProjection* static_projection) = 0;
};

}  // namespace docdb
}  // namespace yb
