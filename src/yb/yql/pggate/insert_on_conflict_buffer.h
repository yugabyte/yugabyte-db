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

#include <utility>
#include <vector>

#include "yb/common/transaction.h"

#include "yb/util/status_fwd.h"

#include "yb/yql/pggate/pg_tools.h"
#include "yb/yql/pggate/ybc_pg_typedefs.h"

namespace yb::pggate {

class InsertOnConflictBuffer {
 public:
  InsertOnConflictBuffer();

  // Functions to manipulate the key cache
  Status AddIndexKey(
      const LightweightTableYbctid& key, const YbcPgInsertOnConflictKeyInfo& key_info);
  Result<YbcPgInsertOnConflictKeyInfo> DeleteIndexKey(const LightweightTableYbctid& key);
  Result<YbcPgInsertOnConflictKeyInfo> DeleteNextIndexKey();
  YbcPgInsertOnConflictKeyState IndexKeyExists(const LightweightTableYbctid& key) const;
  int64_t GetNumIndexKeys() const;

  // Functions to manipulate the intents cache
  void AddIndexKeyIntent(const LightweightTableYbctid& key, SubTransactionId sub_txn_id);
  // Drops the intents added by subtransactions with id >= min_sub_txn_id.
  static void ClearIntentsSince(SubTransactionId min_sub_txn_id);

  // Functions to manipulate both the key cache and the intents cache
  void Clear(bool clear_intents);
  bool IsEmpty() const;

 private:
  using InsertOnConflictMap = TableYbctidMap<YbcPgInsertOnConflictKeyInfo>;

  YbcPgInsertOnConflictKeyState IndexKeyExists(const TableYbctid& ybctid) const;
  YbcPgInsertOnConflictKeyInfo DoDeleteIndexKey(InsertOnConflictMap::iterator& iter);

  InsertOnConflictMap keys_; // a map holding tuple IDs and their corresponding index scan slots

  // An iterator to the map holding the index scan slots. Used to drop the slots one by one.
  InsertOnConflictMap::iterator keys_iter_;

  struct Intents {
    TableYbctidSet keys;  // tuple IDs representing modified tuples
    // The same keys in insertion order, each with the subtransaction that added it. Subtransaction
    // ids only grow, so the keys of a live subtransaction and its descendants form a suffix. A
    // rollback drops that suffix without visiting the older keys.
    std::vector<std::pair<SubTransactionId, const TableYbctid*>> log;
  };

  // Returns the intents shared by all buffers of the session.
  static Intents& GetIntents();
};

}  // namespace yb::pggate
