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

#include <iterator>
#include <utility>

#include "yb/common/pgsql_protocol.pb.h"

template<class PB>
bool HasSkipIntents(const PB& pb) {
  if constexpr (requires { pb.skip_intents_write(); }) {
    return pb.skip_intents_write();
  } else {
    static_assert(requires { pb.skip_intents_read(); });
    return pb.skip_intents_read();
  }
}

template<class PB>
bool ReadAtInTxnLimit(const PB& pb) {
  return pb.read_at_in_txn_limit();
}

// Grouped aggregate pushdown is an aggregate request with a column-ref target (the group key).
// Plain aggregate pushdown has only aggregate targets.
template<class PB>
bool IsGroupedAggregateRead(const PB& req) {
  if (!req.is_aggregate()) {
    return false;
  }
  for (const auto& target : req.targets()) {
    if (target.has_column_id()) {
      return true;
    }
  }
  return false;
}

// The packed_rows of a write request hold a ybctid followed by the packed row value for each row.

template<class PB>
size_t NumPackedRows(const PB& req) {
  return req.packed_rows().size() / 2;
}

template<class Iterator>
class PackedRowIterator {
 public:
  explicit PackedRowIterator(Iterator it) : it_(it) {}

  // Returns the ybctid and the packed row value.
  auto operator*() const {
    return std::pair<decltype(*it_), decltype(*it_)>(*it_, *std::next(it_));
  }

  PackedRowIterator& operator++() {
    std::advance(it_, 2);
    return *this;
  }

  bool operator==(const PackedRowIterator& rhs) const = default;

 private:
  Iterator it_;
};

template<class Rows>
class PackedRowsRange {
 public:
  explicit PackedRowsRange(Rows& rows) : rows_(rows) {}

  auto begin() const { return PackedRowIterator(rows_.begin()); }
  auto end() const { return PackedRowIterator(rows_.end()); }

 private:
  Rows& rows_;
};

// Iterates the rows of packed_rows as (ybctid, packed row value) pairs.
template<class Rows>
auto PackedRows(Rows& rows) {
  return PackedRowsRange<Rows>(rows);
}
