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

#include <string>
#include <unordered_set>

#include "yb/util/slice.h"
#include "yb/util/status_fwd.h"

#include "yb/yql/pggate/pg_tools.h"
#include "yb/yql/pggate/ybc_pg_typedefs.h"

namespace yb::pggate {

class InsertOnConflictBuffer {
 public:
  InsertOnConflictBuffer();

  // Functions to manipulate the key cache
  Status AddIndexKey(
      const LightweightTableYbctid& key, const YbcPgInsertOnConflictKeyInfo& key_info,
      Slice row_ybctid);
  Result<YbcPgInsertOnConflictKeyInfo> GetIndexKey(const LightweightTableYbctid& key) const;
  Result<YbcPgInsertOnConflictKeyInfo> DeleteNextIndexKey();
  void RetireRow(Slice row_ybctid);
  YbcPgInsertOnConflictKeyState IndexKeyExists(const LightweightTableYbctid& key) const;
  int64_t GetNumIndexKeys() const;

  // Functions to manipulate the intents cache
  void AddIndexKeyIntent(const LightweightTableYbctid& key);
  void ClearIntents();

  // Functions to manipulate both the key cache and the intents cache
  void Clear(bool clear_intents);
  bool IsEmpty() const;

 private:
  struct KeyEntry {
    YbcPgInsertOnConflictKeyInfo info;
    // The base table row that owns the index key. Empty if the batch read did not fetch the row.
    std::string row_ybctid;
  };

  using InsertOnConflictMap = TableYbctidMap<KeyEntry>;

  YbcPgInsertOnConflictKeyState IndexKeyExists(const TableYbctid& ybctid) const;
  YbcPgInsertOnConflictKeyInfo DoDeleteIndexKey(InsertOnConflictMap::iterator& iter);

  InsertOnConflictMap keys_; // a map holding tuple IDs and their corresponding index scan slots

  // An iterator to the map holding the index scan slots. Used to drop the slots one by one.
  InsertOnConflictMap::iterator keys_iter_;

  // Rows that this command updated after the batch read. Their entries in keys_ hold the old
  // version of the row, so they no longer count as read keys. The entries stay in keys_ because
  // the map owns their slots until the batch ends.
  std::unordered_set<std::string> retired_rows_;

  // Returns a set of tuple IDs representing modified tuples
  static TableYbctidSet& IntentKeys();
};

}  // namespace yb::pggate
