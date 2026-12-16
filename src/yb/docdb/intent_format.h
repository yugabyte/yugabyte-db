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

#include <functional>
#include <optional>

#include "yb/common/doc_hybrid_time.h"
#include "yb/common/read_hybrid_time.h"
#include "yb/common/transaction.h"

#include "yb/docdb/bounded_rocksdb_iterator.h"
#include "yb/docdb/intent_aware_iterator.h"
#include "yb/docdb/transaction_status_cache.h"

#include "yb/dockv/intent.h"
#include "yb/dockv/key_bytes.h"
#include "yb/dockv/value_type.h"

#include "yb/gutil/endian.h"

#include "yb/rocksdb/db.h"

#include "yb/util/byte_buffer.h"
#include "yb/util/status_fwd.h"

namespace yb::docdb {

struct IntentFetchKeyResult {
  Slice key;
  Slice encoded_key;
  DocHybridTime write_time;
  bool same_transaction;
};

struct DecodeStrongWriteIntentResult {
  Slice intent_prefix;
  Slice intent_value;
  EncodedDocHybridTime intent_time;
  EncodedDocHybridTime value_time;
  dockv::IntentTypeSet intent_types;

  // Whether this intent from the same transaction as specified in context.
  bool same_transaction = false;

  // Set for an intent of the same transaction that the command ids of the intent and the read
  // decide to be visible; the in_txn_limit of the read time does not apply to it.
  bool visible_by_command_id = false;

  // Set for an intent of the same transaction that the command ids of the intent and the read
  // hide: one that the reading command or a later one wrote.
  bool hidden_by_command_id = false;

  std::string ToString() const;

  // Returns the upper limit for the "value time" of an intent in order for the intent to be visible
  // in the read results. The "value time" is defined as follows:
  //   - For uncommitted transactions, the "value time" is the time when the intent was written.
  //     Note that same_transaction or in_txn_limit could only be set for uncommited transactions.
  //   - For committed transactions, the "value time" is the commit time.
  //
  // The logic here is as follows:
  //   - When a transaction is reading its own intents, the in_txn_limit allows a statement to
  //     avoid seeing its own partial results. This is necessary for statements such as INSERT ...
  //     SELECT to avoid reading rows that the same statement generated and going into an infinite
  //     loop.
  //   - If an intent's hybrid time is greater than the tablet's local limit, then this intent
  //     cannot lead to a read restart and we only need to see it if its commit time is less than or
  //     equal to read_time.
  //   - If an intent's hybrid time is <= than the tablet's local limit, then we cannot claim that
  //     the intent was written after the read transaction began based on the local limit, and we
  //     must compare the intent's commit time with global_limit and potentially perform a read
  //     restart, because the transaction that wrote the intent might have been committed before our
  //     read transaction begin.
  const EncodedDocHybridTime& MaxAllowedValueTime(const EncodedReadHybridTime& read_time) const;
};

inline std::ostream& operator<<(std::ostream& out, const DecodeStrongWriteIntentResult& result) {
  return out << result.ToString();
}

// Decodes intent based on intent_iterator and its transaction commit time if intent is a strong
// write intent, intent is not for row locking, and transaction is already committed at specified
// time or is current transaction.
// Returns HybridTime::kMin as value_time otherwise.
// For the current transaction, when both the intent and the read carry a YSQL command id, returns
// kMin if the intent's command id is not below the read's, and otherwise the intent record hybrid
// time with visible_by_command_id set, so that the caller skips the in_txn_limit check. Without
// both command ids, returns the intent record hybrid time.
// Consumes intent from value_slice leaving only value itself.
Result<DecodeStrongWriteIntentResult> DecodeStrongWriteIntent(
    const TransactionOperationContext& txn_op_context,
    rocksdb::Iterator* intent_iter,
    TransactionStatusCache* transaction_status_cache);

// The highest YSQL command id that the intents of the transaction of txn_op_context record on the
// doc key encoded_doc_key or on its subkeys, leaving out the intents of its aborted
// subtransactions. nullopt if none of them records one, or if txn_op_context has no transaction.
// The tablet decides by it, as heap_update and heap_delete decide by a tuple's cmax, whether a
// command of the transaction modified the row already.
Result<std::optional<uint32_t>> MaxOwnIntentCommandId(
    rocksdb::DB* intents_db, Slice encoded_doc_key,
    const TransactionOperationContext& txn_op_context);

// Called before the intents of each pair are enumerated.
using EnumerateIntentsPairCallback = std::function<void(const LWKeyValuePairPB&)>;

Status EnumerateIntents(
    const ArenaList<LWKeyValuePairPB>& kv_pairs,
    const dockv::EnumerateIntentsCallback& functor,
    dockv::PartialRangeKeyIntents partial_range_key_intents,
    dockv::SkipPrefixLocks skip_prefix_locks = dockv::SkipPrefixLocks::kFalse,
    const EnumerateIntentsPairCallback& pair_callback = {});

// Class that is used while combining external intents into single key value pair.
class ExternalIntentsProvider {
 public:
  // Set output key.
  virtual void SetKey(const Slice& slice) = 0;

  // Set output value.
  virtual void SetValue(const Slice& slice) = 0;

  // Get next external intent, returns false when there are no more intents.
  virtual std::optional<std::pair<Slice, Slice>> Next() = 0;

  virtual const Uuid& InvolvedTablet() = 0;

  virtual ~ExternalIntentsProvider() = default;
};

// A marker byte followed by a big endian uint32_t, or nothing if value is empty.
inline auto EncodeMarkedUInt32(char marker, std::optional<uint32_t> value) {
  // The encoding takes 1 + sizeof(uint32_t) bytes, while a ByteBuffer holds at least
  // sizeof(void*) bytes inline.
  constexpr size_t kBufferSize = 8;
  static_assert(1 + sizeof(uint32_t) <= kBufferSize);
  ByteBuffer<kBufferSize> result;
  if (value) {
    auto big_endian_value = BigEndian::FromHost32(*value);
    result.AppendWithPrefix(marker, Slice::FromPod(&big_endian_value));
  }
  return result;
}

// The subtransaction id as intent values store it: the kSubTransactionId marker followed by the big
// endian id, empty for kMinSubTransactionId.
inline auto EncodeSubTransactionId(SubTransactionId id) {
  static_assert(sizeof(SubTransactionId) == sizeof(uint32_t));
  DCHECK_GE(id, kMinSubTransactionId);
  return EncodeMarkedUInt32(
      dockv::KeyEntryTypeAsChar::kSubTransactionId,
      id > kMinSubTransactionId ? std::optional<uint32_t>(id) : std::nullopt);
}

// The command id as intent values store it: the kCommandId marker followed by the big endian id,
// empty when the writer did not record one.
inline auto EncodeCommandId(std::optional<uint32_t> id) {
  return EncodeMarkedUInt32(dockv::ValueEntryTypeAsChar::kCommandId, id);
}

// Combine external intents into single key value pair.
void CombineExternalIntents(
    const TransactionId& txn_id,
    SubTransactionId subtransaction_id,
    ExternalIntentsProvider* provider);

// Returns true for strong write intents that must never become regular records: empty top-level
// conflict locks, row locks, and writes from aborted subtransactions.
bool IsNonRecordStrongWriteIntent(
    Slice doc_path, const dockv::DecodedIntentValue& decoded_value, const SubtxnSet& aborted);

}  // namespace yb::docdb
