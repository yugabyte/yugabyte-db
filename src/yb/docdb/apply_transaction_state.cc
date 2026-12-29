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

#include "yb/docdb/apply_transaction_state.h"

#include "yb/docdb/docdb.h"

#include "yb/dockv/key_bytes.h"

#include "yb/util/format.h"
#include "yb/util/tostring.h"

namespace yb::docdb {

std::string ApplyTransactionState::ToString() const {
  return Format(
      "{ key: $0 write_id: $1 aborted: $2 }", Slice(key).ToDebugString(), write_id, aborted);
}

std::string ApplyStateWithCommitInfo::ToString() const {
  return YB_STRUCT_TO_STRING(state, commit_ht, apply_op_id, log_ht);
}

ApplyTransactionState ApplyResumeStates::StartState(const TransactionId& transaction_id) const {
  const ApplyTransactionState* result = nullptr;
  auto check = [&result](const ApplyTransactionState& state) {
    if (!result || state.key < result->key) {
      result = &state;
    }
  };
  if (regular) {
    check(*regular);
  }
  for (const auto& [_, state] : vector_indexes) {
    check(state);
  }
  if (!result) {
    return {};
  }
  if (result->active()) {
    return *result;
  }
  return ApplyTransactionState {
    .key = TransactionApplyStartKey(transaction_id),
    .write_id = 0,
    .aborted = result->aborted,
  };
}

std::string ApplyResumeStates::ToString() const {
  return YB_STRUCT_TO_STRING(regular, vector_indexes);
}

std::string PendingApplyState::ToString() const {
  return YB_STRUCT_TO_STRING(state, commit_ht, apply_op_id, log_ht, resume_states);
}

std::string TransactionApplyStartKey(const TransactionId& transaction_id) {
  dockv::KeyBytes result;
  AppendTransactionKeyPrefix(transaction_id, &result);
  return result.ToStringBuffer();
}

} // namespace yb::docdb
