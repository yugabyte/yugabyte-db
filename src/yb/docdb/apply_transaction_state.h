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

#include <optional>
#include <string>
#include <unordered_map>

#include "yb/common/doc_hybrid_time.h"
#include "yb/common/entity_ids_types.h"
#include "yb/common/hybrid_time.h"
#include "yb/common/opid.h"
#include "yb/common/transaction.h"

#include "yb/docdb/docdb_fwd.h"

#include "yb/util/result.h"

namespace yb::docdb {

// See ApplyTransactionStatePB for details.
struct ApplyTransactionState {
  std::string key;
  IntraTxnWriteId write_id = 0;
  SubtxnSet aborted;

  bool active() const {
    return !key.empty();
  }

  std::string ToString() const;

  bool operator==(const ApplyTransactionState&) const = default;

  template <class PB>
  void ToPB(PB* pb) const {
    pb->set_key(key);
    pb->set_write_id(write_id);
    aborted.ToPB(pb->mutable_aborted()->mutable_set());
  }

  template <class PB>
  static Result<ApplyTransactionState> FromPB(const PB& pb) {
    return ApplyTransactionState {
      .key = pb.key(),
      .write_id = pb.write_id(),
      .aborted = VERIFY_RESULT(SubtxnSet::FromPB(pb.aborted().set())),
    };
  }
};

struct ApplyStateWithCommitInfo {
  ApplyTransactionState state;
  HybridTime commit_ht;
  OpId apply_op_id;
  // Invalid if the stored state was written by a version that did not store it.
  HybridTime log_ht;

  bool operator==(const ApplyStateWithCommitInfo&) const = default;

  template <class PB>
  void ToPB(PB* pb) const {
    state.ToPB(pb);
    pb->set_commit_ht(commit_ht.ToUint64());
    apply_op_id.ToPB(pb->mutable_apply_op_id());
    if (log_ht) {
      pb->set_log_ht(log_ht.ToUint64());
    }
  }

  template <class PB>
  static Result<ApplyStateWithCommitInfo> FromPB(const PB& pb) {
    return ApplyStateWithCommitInfo {
      .state = VERIFY_RESULT(ApplyTransactionState::FromPB(pb)),
      .commit_ht = HybridTime(pb.commit_ht()),
      .apply_op_id = OpId::FromPB(pb.apply_op_id()),
      .log_ht = HybridTime::FromPB(pb.log_ht()),
    };
  }

  std::string ToString() const;
};

// Where each storage resumes applying a large transaction, e.g. after a restart. The regular DB
// keeps its progress in its apply state record. An inactive state means from the beginning of the
// transaction.
// TODO(#40921): Keep the progress of a vector index in its frontier, see LargeApplyProgressMap.
struct ApplyResumeStates {
  // Not set when the regular DB is not applied.
  std::optional<ApplyTransactionState> regular;

  // By vector index table id. An index without an entry is not applied.
  std::unordered_map<TableId, ApplyTransactionState> vector_indexes;

  // The state the first batch of the apply starts from: the earliest state of the storages.
  ApplyTransactionState StartState(const TransactionId& transaction_id) const;

  std::string ToString() const;
};

// A large transaction apply to resume, e.g. after a restart.
struct PendingApplyState : ApplyStateWithCommitInfo {
  // Null when every storage resumes from state.
  ApplyResumeStatesPtr resume_states = nullptr;

  std::string ToString() const;
};

// The first key of the transaction reverse index. An apply continued from it applies the whole
// transaction.
std::string TransactionApplyStartKey(const TransactionId& transaction_id);

} // namespace yb::docdb
