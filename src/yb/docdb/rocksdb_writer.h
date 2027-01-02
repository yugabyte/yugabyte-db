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

#include <atomic>
#include <functional>
#include <optional>
#include <span>

#include <boost/logic/tribool.hpp>

#include "yb/common/common_types.pb.h"
#include "yb/common/doc_hybrid_time.h"
#include "yb/common/hybrid_time.h"
#include "yb/common/transaction.h"

#include "yb/docdb/docdb_fwd.h"
#include "yb/docdb/consensus_frontier.h"
#include "yb/docdb/docdb.h"
#include "yb/docdb/docdb.fwd.h"
#include "yb/dockv/intent.h"
#include "yb/docdb/storage_set.h"

#include "yb/rocksdb/write_batch.h"

#include "yb/vector_index/vector_index_fwd.h"
#include "yb/vector_index/vector_lsm_deletions.h"

namespace yb {
namespace docdb {

class NonTransactionalWriter : public rocksdb::DirectWriter {
 public:
  NonTransactionalWriter(
    std::reference_wrapper<const LWKeyValueWriteBatchPB> put_batch, HybridTime hybrid_time);

  bool Empty() const;

  Status Apply(rocksdb::DirectWriteHandler& handler) override;

 private:
  const LWKeyValueWriteBatchPB& put_batch_;
  HybridTime hybrid_time_;
};

// Buffer for encoding DocHybridTime
class DocHybridTimeBuffer {
 public:
  DocHybridTimeBuffer();

  Slice EncodeWithValueType(const DocHybridTime& doc_ht) {
    auto end = doc_ht.EncodedInDocDbFormat(buffer_.data() + 1);
    return Slice(buffer_.data(), end);
  }

  Slice EncodeWithValueType(HybridTime ht, IntraTxnWriteId write_id) {
    return EncodeWithValueType(DocHybridTime(ht, write_id));
  }
 private:
  std::array<char, 1 + kMaxBytesPerEncodedHybridTime> buffer_;
};

// Whether an intent is written with the top-level subtransaction ID and not with the ID of the
// batch's subtransaction. A rollback to savepoint does not release such an intent.
YB_STRONGLY_TYPED_BOOL(InTopLevelSubTransaction);

class TransactionalWriter : public rocksdb::DirectWriter {
 public:
  TransactionalWriter(
      std::reference_wrapper<const LWKeyValueWriteBatchPB> put_batch,
      HybridTime hybrid_time,
      const TransactionId& transaction_id,
      IsolationLevel isolation_level,
      dockv::PartialRangeKeyIntents partial_range_key_intents,
      const Slice& replicated_batches_state,
      IntraTxnWriteId intra_txn_write_id,
      tablet::TransactionIntentApplier* applier,
      dockv::SkipPrefixLocks skip_prefix_locks = dockv::SkipPrefixLocks::kFalse);

  Status Apply(rocksdb::DirectWriteHandler& handler) override;

  IntraTxnWriteId intra_txn_write_id() const {
    return intra_txn_write_id_;
  }

  void SetMetadataToStore(const LWTransactionMetadataPB* value) {
    metadata_to_store_ = value;
  }

 private:
  // Writes the given intents on one key.
  Status operator()(
      dockv::IntentTypeSet intent_types, dockv::AncestorDocKey ancestor_doc_key,
      dockv::FullDocKey full_doc_key, Slice value_slice, dockv::KeyBytes* key,
      dockv::LastKey last_key, dockv::IsRowLock is_row_lock, dockv::IsTopLevelKey is_top_level_key,
      boost::tribool pk_is_known,
      InTopLevelSubTransaction in_top_level_subtransaction = InTopLevelSubTransaction::kFalse);

  // Writes the intents of one key of read_pairs.
  Status AddReadIntents(
      dockv::IntentTypeSet intent_types, dockv::AncestorDocKey ancestor_doc_key,
      dockv::FullDocKey full_doc_key, Slice value_slice, dockv::KeyBytes* key,
      dockv::LastKey last_key, dockv::IsRowLock is_row_lock, dockv::IsTopLevelKey is_top_level_key,
      boost::tribool pk_is_known);

  Status Finish();
  // Writes one record per key of weak_intents, with the given subtransaction ID.
  Status AddWeakIntents(
      const std::unordered_map<KeyBuffer, dockv::IntentTypeSet, ByteBufferHash>& weak_intents,
      SubTransactionId intent_subtransaction_id);
  Status AddWeakIntent(
      const std::pair<KeyBuffer, dockv::IntentTypeSet>& intent_and_types,
      const std::array<Slice, 3>& value,
      DocHybridTimeBuffer* doc_ht_buffer);

  const LWKeyValueWriteBatchPB& put_batch_;
  HybridTime hybrid_time_;
  TransactionId transaction_id_;
  IsolationLevel isolation_level_;
  dockv::PartialRangeKeyIntents partial_range_key_intents_;
  Slice replicated_batches_state_;
  IntraTxnWriteId intra_txn_write_id_;
  IntraTxnWriteId write_id_ = 0;
  const LWTransactionMetadataPB* metadata_to_store_ = nullptr;
  tablet::TransactionIntentApplier* applier_;
  dockv::SkipPrefixLocks skip_prefix_locks_ = dockv::SkipPrefixLocks::kFalse;

  // TODO(dtxn) weak & strong intent in one batch.
  // TODO(dtxn) extract part of code knowing about intents structure to lower level.
  // Handler is initialized in Apply method, and not used after apply returns.
  rocksdb::DirectWriteHandler* handler_;
  RowMarkType row_mark_;
  SubTransactionId subtransaction_id_;
  // Weak intents to write with subtransaction_id_.
  std::unordered_map<KeyBuffer, dockv::IntentTypeSet, ByteBufferHash> weak_intents_;
  // Weak intents to write with kMinSubTransactionId. Used only inside a subtransaction.
  std::unordered_map<KeyBuffer, dockv::IntentTypeSet, ByteBufferHash> top_level_weak_intents_;
};

class PostApplyMetadataWriter : public rocksdb::DirectWriter {
 public:
  explicit PostApplyMetadataWriter(std::span<const PostApplyTransactionMetadata> metadatas);

  Status Apply(rocksdb::DirectWriteHandler& handler) override;

 private:
  std::span<const PostApplyTransactionMetadata> metadatas_;
};

class TransactionMetadataUpdateWriter : public rocksdb::DirectWriter {
 public:
  TransactionMetadataUpdateWriter(
      Slice transaction_id, HybridTime update_time, const LWTransactionMetadataPB& metadata_update);

  Status Apply(rocksdb::DirectWriteHandler& handler) override;

 private:
  Slice transaction_id_;
  HybridTime update_time_;
  const LWTransactionMetadataPB& metadata_update_;
};

YB_STRONGLY_TYPED_BOOL(IgnoreMaxApplyLimit);

// Base class used by IntentsWriter to handle found intents.
class IntentsWriterContext {
 public:
  IntentsWriterContext(
      const TransactionId& transaction_id, IgnoreMaxApplyLimit ignore_max_apply_limit);

  virtual ~IntentsWriterContext() = default;

  // Called at the start of iteration. Passed key of the first found entry, if present.
  virtual void Start(const std::optional<Slice>& first_key) {}

  // Called on every reverse index entry.
  // key - entry key.
  // value - entry value.
  // metadata - whether entry is metadata entry or not.
  // Returns true if we should interrupt iteration, false otherwise.
  virtual Result<bool> Entry(
      const Slice& key, const Slice& value, bool metadata,
      rocksdb::DirectWriteHandler& handler) = 0;

  // ids are the vector ids deleted by a batch of subtransaction_id. A
  // ValueEntryType::kDeleteVectorIds record has no subtransaction id and passes
  // kMinSubTransactionId, so it is applied even when the subtransaction of its batch was rolled
  // back.
  virtual Status DeleteVectorIds(
      Slice key, SubTransactionId subtransaction_id, Slice ids,
      rocksdb::DirectWriteHandler& handler) = 0;

  virtual Status Complete(rocksdb::DirectWriteHandler& handler, bool transaction_finished) = 0;

  // Called from IntentsWriter::WriteApplied.
  virtual void WriteApplied() {}

  const TransactionId& transaction_id() const {
    return transaction_id_;
  }

  ApplyTransactionState& apply_state() {
    return apply_state_;
  }

  bool reached_records_limit() const {
    return left_records_ <= 0;
  }

  void RegisterRecord() {
    --left_records_;
  }

 protected:
  void SetApplyState(
      const Slice& key, IntraTxnWriteId write_id, const SubtxnSet& aborted) {
    apply_state_.key = key.ToBuffer();
    apply_state_.write_id = write_id;
    apply_state_.aborted = aborted;
  }

 private:
  TransactionId transaction_id_;
  ApplyTransactionState apply_state_;
  int64_t left_records_;
};

// Base class for IntentsWriterContext that provides an iterator for intents.
class IntentsWriterContextBase : public IntentsWriterContext {
 public:
  IntentsWriterContextBase(
      const TransactionId& transaction_id,
      IgnoreMaxApplyLimit ignore_max_apply_limit,
      rocksdb::DB* intents_db,
      const KeyBounds* key_bounds,
      HybridTime file_filter_ht);

  virtual ~IntentsWriterContextBase() = default;

 protected:
  BoundedRocksDbIterator intent_iter_;
};

struct ExternalTxnApplyStateData;
using ExternalTxnApplyState = std::map<TransactionId, ExternalTxnApplyStateData>;

class IntentsWriter : public rocksdb::DirectWriter {
 public:
  IntentsWriter(const Slice& start_key,
                HybridTime file_filter_ht,
                rocksdb::DB* intents_db,
                IntentsWriterContext* context,
                bool ignore_metadata = false,
                const Slice& key_to_apply = Slice());

  Status Apply(rocksdb::DirectWriteHandler& handler) override;
  void WriteApplied() override;
  bool key_applied() { return key_applied_; }

 private:
  Slice start_key_;
  rocksdb::DB* intents_db_;
  IntentsWriterContext& context_;
  dockv::KeyBytes txn_reverse_index_prefix_;
  Slice reverse_index_upperbound_;
  BoundedRocksDbIterator reverse_index_iter_;

  // For removing advisory locks only.
  // If true, don't remove txn metadata entry, for unlock all operation.
  bool ignore_metadata_;
  // If not empty, only remove entry with this key, for unlock a specific lock.
  Slice key_to_apply_;
  // If the lock specified by key_to_apply_ has been applied.
  bool key_applied_ = false;
};

class FrontierSchemaVersionUpdater {
 public:
  FrontierSchemaVersionUpdater(
      SchemaPackingProvider& schema_packing_provider, ConsensusFrontiers& frontiers)
      : schema_packing_provider_(schema_packing_provider), frontiers_(frontiers) {}

  SchemaPackingProvider& schema_packing_provider() const {
    return schema_packing_provider_;
  }

 protected:
  Status UpdateSchemaVersion(Slice key, Slice value);
  void FlushSchemaVersion();

  SchemaPackingProvider& schema_packing_provider_;
  ConsensusFrontiers& frontiers_;

 private:
  Uuid schema_version_table_ = Uuid::Nil();
  ColocationId schema_version_colocation_id_ = 0;
  SchemaVersion min_schema_version_ = std::numeric_limits<SchemaVersion>::max();
  SchemaVersion max_schema_version_ = std::numeric_limits<SchemaVersion>::min();
};

class VectorIndexesUpdater {
 public:
  // The vectors are inserted with holds on their chunks added to chunk_holds, see
  // vector_index::VectorLSMInsertContext::chunk_holds.
  // apply_to_storages is referenced, the caller may extend it between Feed calls.
  VectorIndexesUpdater(
      DocVectorIndexesPtr indexes, SchemaPackingProvider& schema_packing_provider,
      ConsensusFrontiers& frontiers, std::reference_wrapper<const StorageSet> apply_to_storages,
      vector_index::VectorLSMChunkHolds& chunk_holds, bool xcluster_target = false);

  // write_time is the time the regular record is written at. The reverse mapping entry is written
  // at the same time, and the vector index feed is gated by it.
  Status Feed(
      rocksdb::DirectWriteHandler& handler, Slice key, Slice value, DocHybridTime write_time);

  // Adds the deletions of ids, vector ids one after another, to the indexes without the reverse
  // mapping: compaction has nothing else to drop their deleted vectors by. write_ht is the time of
  // the reverse mapping tombstones, and gates the indexes as it does the rows, see
  // IntentApplyShouldUpdateVectorIndex. On an xCluster target it is a source time. deletion_ht is
  // the local time of the deletions, see VectorLSMOptions::deletions_cutoff.
  Status DeleteVectors(Slice ids, HybridTime write_ht, HybridTime deletion_ht);

  Status Complete();

  // Whether an index this update applies to takes the row with the specified key, written at
  // write_ht.
  bool AppliesToRow(Slice key, HybridTime write_ht) const;

 private:
  template <class Decoder>
  Status FeedPackedRow(
      rocksdb::DirectWriteHandler& handler, size_t prefix_size, Slice key, Slice value);

  // Table-owned vector reverse mapping. When indexes_ is set, also inserts into vector indexes
  // in the same pass (one FetchValue per vector column; required for V2 decoder).
  template <class Decoder>
  Status FeedPackedRowTableOwnedReverseMapping(
      rocksdb::DirectWriteHandler& handler, Decoder& decoder, Slice key);

  // Legacy reverse mapping and vector index updates driven by the indexes list.
  template <class Decoder>
  Status FeedPackedRowLegacyVectorIndexes(
      rocksdb::DirectWriteHandler& handler, Decoder& decoder, Slice key);

  bool ApplyToVectorIndex(size_t index) const {
    return apply_to_storages_.TestVectorIndex(index);
  }

  bool IntentApplyShouldUpdateVectorIndex(
      const DocVectorIndex& vector_index, HybridTime write_ht) const;

  // Whether the table with the specified key prefix writes the vector reverse mapping. Fixed at
  // table creation, so it does not depend on the schema version the row is packed with.
  Result<bool> TableWritesVectorReverseMapping(Slice table_key_prefix);

  // Returns the batch of the index with the specified position, creating it on first use.
  DocVectorIndexInsertBatch& Batch(size_t index);

  DocVectorIndexesPtr indexes_;
  SchemaPackingProvider& schema_packing_provider_;
  ConsensusFrontiers& frontiers_;
  const StorageSet& apply_to_storages_;
  vector_index::VectorLSMChunkHolds& chunk_holds_;
  const bool xcluster_target_;
  // Write time of the record being fed, see Feed.
  DocHybridTime write_time_;

  struct IndexBatch {
    // Created when the index gets a row, possibly with a NULL vector, or a deletion, see Complete.
    DocVectorIndexInsertBatchPtr insert_batch;
    vector_index::VectorLSMDeletionList deletions;
  };

  std::vector<IndexBatch> batches_;
  // The table the cached values below belong to, they are all replaced when it changes.
  KeyBuffer table_key_prefix_;
  std::optional<bool> table_writes_vector_reverse_mapping_;
  std::shared_ptr<const dockv::SchemaPacking> schema_packing_;
  SchemaVersion schema_packing_version_ = std::numeric_limits<SchemaVersion>::max();
  bool schema_packing_owns_vector_reverse_mapping_ = false;
};

using ApplyIntentsContextCompleteListener = boost::function<void(const ConsensusFrontiers&)>;

class ApplyIntentsContext : public IntentsWriterContextBase,
                            public FrontierSchemaVersionUpdater {
 public:
  ApplyIntentsContext(
      const TabletId& tablet_id, const TransactionId& transaction_id,
      const ApplyTransactionState* apply_state, const SubtxnSet& aborted, HybridTime commit_ht,
      HybridTime log_ht, HybridTime file_filter_ht, const OpId& apply_op_id,
      const KeyBounds* key_bounds, SchemaPackingProvider& schema_packing_provider,
      ConsensusFrontiers& frontiers, rocksdb::DB* intents_db,
      DocVectorIndexesPtr vector_indexes, const StorageSet& apply_to_storages,
      const ApplyResumeStates* resume_states, TableType table_type,
      ApplyIntentsContextCompleteListener complete_listener);

  ~ApplyIntentsContext() override;

  void Start(const std::optional<Slice>& first_key) override;

  Result<bool> Entry(
      const Slice& key, const Slice& value, bool metadata,
      rocksdb::DirectWriteHandler& handler) override;

  Status Complete(rocksdb::DirectWriteHandler& handler, bool finished) override;

  Status DeleteVectorIds(
      Slice key, SubTransactionId subtransaction_id, Slice ids,
      rocksdb::DirectWriteHandler& handler) override;

  // Releases the holds on the vector index chunks the applied intents were inserted into.
  void WriteApplied() override;

 private:
  Result<bool> StoreApplyState(const Slice& key, rocksdb::DirectWriteHandler& handler);

  bool ApplyToRegularDB() const {
    return apply_to_storages_.TestRegularDB();
  }

  // Adds the storages that start at or before key to apply_to_storages_.
  void StartStorages(Slice key) {
    if (!storage_starts_.empty()) {
      DoStartStorages(key);
    }
  }

  void DoStartStorages(Slice key);

  // Sets the storages of an apply resumed after a restart, each from its own state, instead of
  // apply_to_storages_. Such an apply has an apply state.
  void InitResumedStorages(
      const ApplyResumeStates& resume_states, const DocVectorIndexes* vector_indexes);

  const TabletId& tablet_id_;
  const ApplyTransactionState* apply_state_;
  const SubtxnSet& aborted_;
  IntraTxnWriteId write_id_;
  const HybridTime commit_ht_;
  const HybridTime log_ht_;
  const OpId apply_op_id_;
  const KeyBounds* key_bounds_;
  // The storages started so far, see storage_starts_.
  StorageSet apply_to_storages_;
  // The storages of a resumed apply that start later, by start key and StorageSet bit.
  std::vector<std::pair<std::string, size_t>> storage_starts_;
  std::optional<VectorIndexesUpdater> vector_indexes_updater_;

  ApplyIntentsContextCompleteListener complete_listener_;
  rocksdb::DB* intents_db_;

  // Released by WriteApplied, at the latest on destruction.
  vector_index::VectorLSMChunkHolds chunk_holds_;
};

class RemoveIntentsContext : public IntentsWriterContext {
 public:
  RemoveIntentsContext(const TransactionId& transaction_id, uint8_t reason);

  Result<bool> Entry(
      const Slice& key, const Slice& value, bool metadata,
      rocksdb::DirectWriteHandler& handler) override;

  Status Complete(rocksdb::DirectWriteHandler& handler, bool finished) override;

  Status DeleteVectorIds(
      Slice key, SubTransactionId subtransaction_id, Slice ids,
      rocksdb::DirectWriteHandler& handler) override;

 private:
  uint8_t reason_;
};

// Usually put_batch contains only records that should be applied to regular DB.
// So apply_external_transactions will be empty and regular_entry will be true.
//
// But in general case on consumer side of CDC put_batch could contain various kinds of records,
// that should be applied into regular and intents db.
// They are:
// apply_external_transactions
//   The list of external transactions that should be applied.
//   For each such transaction we should lookup for existing external intents (stored in intents DB)
//   and convert them to Put command in regular_write_batch plus SingleDelete command in
//   intents_write_batch.
// write_pairs
//   Could contain regular entries, that should be stored into regular DB as is.
//   Also pair could contain external intents, that should be stored into intents DB.
//   But if apply_external_transactions contains transaction for those external intents, then
//   those intents will be applied directly to regular DB, avoiding unnecessary write to intents DB.
//   This case is very common for short running transactions.
class NonTransactionalBatchWriter : public rocksdb::DirectWriter,
                                    public FrontierSchemaVersionUpdater {
 public:
  NonTransactionalBatchWriter(
      std::reference_wrapper<const LWKeyValueWriteBatchPB> put_batch, HybridTime write_hybrid_time,
      HybridTime batch_hybrid_time, rocksdb::DB* intents_db,
      rocksdb::WriteBatch* intents_write_batch, const KeyBounds& key_bounds,
      SchemaPackingProvider& schema_packing_provider, ConsensusFrontiers& frontiers,
      const DocVectorIndexesPtr& vector_indexes, const StorageSet& apply_to_storages,
      TableType table_type, std::atomic<bool>* can_advance_intents_flush_op_id,
      XClusterTargetApplied xcluster_target_applied);

  ~NonTransactionalBatchWriter() override;

  bool Empty() const;

  Status Apply(rocksdb::DirectWriteHandler& handler) override;

  // Re-notify for table tombstones discovered while applying external intents. Call after
  // WriteToRocksDB returns so the regular-DB write is visible: external intents are not
  // IntentAwareIterator-visible, so a miss between the in-loop notify and memtable publish can
  // cache "no tombstone" under the already-raised watermark; this second notify bumps generation
  // and clears that poison. No-op when no such tombstone was seen.
  void FlushPendingTableTombstoneNotifies();

  // Releases the holds on the vector index chunks this writer inserted into. This has to happen as
  // soon as the regular DB write returned, before the intents DB write of the same op: when that
  // write stalls, the intents DB flush waits for the vector indexes to flush, which a held chunk
  // blocks.
  void WriteApplied() override;

 private:
  // Reads all stored external intents for provided transactions and prepares batches that will
  // apply them into regular db and remove from intents db.
  Status PrepareApplyExternalIntents(
      ExternalTxnApplyState& apply_external_transactions, rocksdb::DirectWriteHandler& handler);

  // Adds external pair to write batch.
  // Returns true if add was skipped because pair is a regular (non external) record.
  Result<bool> AddEntryToWriteBatch(
      const yb::docdb::LWKeyValuePairPB& kv_pair,
      ExternalTxnApplyState& apply_external_transactions,
      rocksdb::DirectWriteHandler& regular_write_handler,
      IntraTxnWriteId& write_id);

  // Parse the merged external intent value, and write them to regular writer handler. Also updates
  // min/max schema version.
  // Returns whether the batch can be deleted: false when it holds intents a later apply needs.
  Result<bool> PrepareApplyExternalIntentsBatch(
      Slice original_input_value, ExternalTxnApplyStateData& apply_data,
      rocksdb::DirectWriteHandler& regular_write_handler);

  const LWKeyValueWriteBatchPB& put_batch_;
  HybridTime write_hybrid_time_;
  HybridTime batch_hybrid_time_;
  BoundedRocksDbIterator intents_db_iter_;
  Slice intents_db_iter_upperbound_;
  rocksdb::WriteBatch* intents_write_batch_;
  // External intents outside the tablet's key bounds are not applied.
  const KeyBounds& key_bounds_;
  DocVectorIndexesPtr vector_indexes_;
  StorageSet apply_to_storages_;
  TableType table_type_;
  std::atomic<bool>* can_advance_intents_flush_op_id_;
  const XClusterTargetApplied xcluster_target_applied_;

  // Table-tombstone (key, value, write_ht) triples seen while applying external intents. Flushed
  // via FlushPendingTableTombstoneNotifies after WriteToRocksDB (see that method's comment).
  struct PendingTableTombstoneNotify {
    std::string key;
    std::string value;
    HybridTime write_ht;
  };
  std::vector<PendingTableTombstoneNotify> pending_table_tombstone_notifies_;

  // Released by WriteApplied, at the latest on destruction.
  vector_index::VectorLSMChunkHolds chunk_holds_;

  // Shared by all records the op applies, see Apply.
  std::optional<VectorIndexesUpdater> vector_indexes_updater_;
};

// Context class for dumping intents records for a transaction.
class DumpIntentsContext : public IntentsWriterContextBase {
 public:
  DumpIntentsContext(
      const TransactionId& transaction_id,
      rocksdb::DB* intents_db,
      SchemaPackingProvider* schema_packing_provider);

  void Start(const std::optional<Slice>& first_key) override;

  Result<bool> Entry(
      const Slice& reverse_index_key, const Slice& reverse_index_value, bool metadata,
      rocksdb::DirectWriteHandler& handler) override;

  Status DeleteVectorIds(
      Slice key, SubTransactionId subtransaction_id, Slice ids,
      rocksdb::DirectWriteHandler& handler) override;

  Status Complete(rocksdb::DirectWriteHandler& handler, bool transaction_finished) override;

 private:
  SchemaPackingProvider* schema_packing_provider_;
  int64_t intent_count_ = 0;
};

} // namespace docdb
} // namespace yb
