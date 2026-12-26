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

#include "yb/common/ql_type.h"

#include "yb/common/transaction.h"
#include "yb/docdb/docdb-internal.h"
#include "yb/docdb/docdb-test.h"

#include "yb/docdb/apply_transaction_state.h"
#include "yb/docdb/consensus_frontier.h"
#include "yb/docdb/docdb.messages.h"
#include "yb/docdb/doc_vector_index.h"
#include "yb/docdb/rocksdb_writer.h"
#include "yb/dockv/doc_vector_id.h"
#include "yb/dockv/dockv_fwd.h"
#include "yb/dockv/key_entry_value.h"
#include "yb/dockv/partition.h"

#include "yb/util/fast_varint.h"

#include "yb/vector_index/vector_index_fwd.h"
#include "yb/vector_index/vector_lsm_deletions.h"

DECLARE_int32(txn_max_apply_batch_records);

namespace yb::docdb {

static const char* kTabletUUID = "4c3e1d91-5ea7-4449-8bb3-8b0a3f9ae903";
static const char* kTxnId = "0000000000000001";

// Minimal DocVectorIndex test double for the external-apply vector-feed gating test (GH#31899).
// Only the methods the external apply touches are functional -- indexed_table_key_prefix(),
// column_id(), hybrid_time(), and Insert() (which records how many entries were fed). Everything
// else is unreachable on this path and fatal if called.
class CountingVectorIndex : public DocVectorIndex {
 public:
  struct CountingBatch : public DocVectorIndexInsertBatch {
    Status Add(Slice value, Slice ybctid, DocHybridTime write_time) override {
      ++num_entries;
      return Status::OK();
    }

    size_t num_entries = 0;
  };

  CountingVectorIndex(
      Slice table_key_prefix, ColumnId column_id, HybridTime hybrid_time, TableId table_id)
      : table_key_prefix_(table_key_prefix.ToBuffer()), column_id_(column_id),
        hybrid_time_(hybrid_time), table_id_(std::move(table_id)) {}

  Slice indexed_table_key_prefix() const override { return table_key_prefix_; }
  ColumnId column_id() const override { return column_id_; }
  HybridTime hybrid_time() const override { return hybrid_time_; }
  uint64_t split_generation() const override { return 0; }
  DocVectorIndexInsertBatchPtr CreateInsertBatch() const override {
    return std::make_unique<CountingBatch>();
  }
  Result<size_t> Insert(
      DocVectorIndexInsertBatch&& batch, const InsertOptions& options) override {
    auto num_entries = down_cast<CountingBatch&>(batch).num_entries;
    inserted_entries_ += num_entries;
    ++insert_calls_;
    deletions_.insert(deletions_.end(), options.deletions.begin(), options.deletions.end());
    return num_entries;
  }
  size_t inserted_entries() const { return inserted_entries_; }
  size_t insert_calls() const { return insert_calls_; }
  const vector_index::VectorLSMDeletionList& deletions() const { return deletions_; }

  // An index without the reverse mapping, so the apply also adds the deletions to it.
  bool HasReverseMapping() const override { return false; }

  // Unused on the external-apply vector-feed path, which decides the reverse mapping writes by
  // the table.
  bool StoresPayload() const override { return false; }

  const TableId& table_id() const override { return table_id_; }

  // Unused on the external-apply vector-feed path.
  const PgVectorIdxOptionsPB& options() const override { LOG(FATAL) << "Unexpected call"; }
  const std::string& path() const override { LOG(FATAL) << "Unexpected call"; }
  const DocVectorIndexContext& context() const override { LOG(FATAL) << "Unexpected call"; }
  const DocVectorIndexMetrics& metrics() const override { LOG(FATAL) << "Unexpected call"; }
  Result<bool> IsEligibleVector(Slice) const override { LOG(FATAL) << "Unexpected call"; }
  std::optional<vector_index::VectorLSMDeletionsLookup> DeletionsLookup() const override {
    LOG(FATAL) << "Unexpected call";
  }
  HybridTime MinVectorHybridTime() const override {
    LOG(FATAL) << "Unexpected call";
  }
  Result<DocVectorIndexViewPtr> CreateImmutableView() override {
    LOG(FATAL) << "Unexpected call";
  }
  size_t EstimateNumVectorsForBytes(size_t) const override { LOG(FATAL) << "Unexpected call"; }
  size_t DefaultChunkCapacity() const override { LOG(FATAL) << "Unexpected call"; }
  Result<DocVectorIndexSearchResult> Search(
      Slice, const vector_index::SearchOptions&, bool, DocVectorIndexReverseMappingReader*)
      override {
    LOG(FATAL) << "Unexpected call";
  }
  Result<EncodedDistance> Distance(Slice, Slice) override { LOG(FATAL) << "Unexpected call"; }
  Result<bool> VectorMatches(Slice, Slice) const override { LOG(FATAL) << "Unexpected call"; }
  void EnableAutoCompactions() override { LOG(FATAL) << "Unexpected call"; }
  Status Compact() override { LOG(FATAL) << "Unexpected call"; }
  Status WaitForCompaction() override { LOG(FATAL) << "Unexpected call"; }
  Status Flush() override { LOG(FATAL) << "Unexpected call"; }
  Status ModifyFlushedFrontier(
      const ConsensusFrontier&, rocksdb::FrontierModificationMode) override {
    LOG(FATAL) << "Unexpected call";
  }
  Result<bool> AdvanceFlushedOpId(const OpId&) override { LOG(FATAL) << "Unexpected call"; }
  Status WaitForFlush() override { LOG(FATAL) << "Unexpected call"; }
  storage::FrontierInfo GetFrontiers(storage::FrontierKinds) override {
    LOG(FATAL) << "Unexpected call";
  }
  storage::FlushAbility GetFlushAbility(storage::IncludeMemTableWithoutEntries) override {
    LOG(FATAL) << "Unexpected call";
  }
  Status GetFlushStatus() const override { LOG(FATAL) << "Unexpected call"; }
  Status CreateCheckpoint(const std::string&) override { LOG(FATAL) << "Unexpected call"; }
  const std::string& ToString() const override { LOG(FATAL) << "Unexpected call"; }
  void StartDestroy() override { LOG(FATAL) << "Unexpected call"; }
  Status Destroy() override { LOG(FATAL) << "Unexpected call"; }
  Result<size_t> TotalEntries() const override { LOG(FATAL) << "Unexpected call"; }
  uint64_t OnDiskSize() const override { LOG(FATAL) << "Unexpected call"; }
  void StartShutdown() override { LOG(FATAL) << "Unexpected call"; }
  void CompleteShutdown() override { LOG(FATAL) << "Unexpected call"; }
  bool TEST_HasBackgroundInserts() const override { LOG(FATAL) << "Unexpected call"; }
  size_t TEST_NextManifestFileNo() const override { LOG(FATAL) << "Unexpected call"; }

  bool ComputeParentDataCompacted() const override { return true; }

 private:
  const std::string table_key_prefix_;
  const ColumnId column_id_;
  const HybridTime hybrid_time_;
  const TableId table_id_;
  size_t inserted_entries_ = 0;
  size_t insert_calls_ = 0;
  vector_index::VectorLSMDeletionList deletions_;
};

class NonTransactionalBatchWriterTest : public DocDBTestBase {
 public:
  void SetUp() override {
    DocDBTestBase::SetUp();

    // Needed to ensure that intents are ordered deterministically.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_docdb_sort_weak_intents) = true;
  }

  Schema CreateSchema() override { return Schema(); }

  Status SendWriteBatch(
      const docdb::LWKeyValueWriteBatchPB& put_batch, HybridTime write_ht, HybridTime batch_ht,
      const DocVectorIndexesPtr& vector_indexes = nullptr,
      const StorageSet& apply_to_storages = StorageSet::All(),
      TableType table_type = TableType::PGSQL_TABLE_TYPE,
      std::atomic<bool>* can_advance_intents_flush_op_id = nullptr,
      XClusterTargetApplied xcluster_target_applied = XClusterTargetApplied::kFalse,
      const KeyBounds& key_bounds = KeyBounds::kNoBounds) {
    ConsensusFrontiers frontiers;
    rocksdb::WriteBatch intents_write_batch;
    NonTransactionalBatchWriter batcher(
        put_batch, write_ht, batch_ht, intents_db(), &intents_write_batch, key_bounds, *this,
        frontiers, vector_indexes, apply_to_storages, table_type, can_advance_intents_flush_op_id,
        xcluster_target_applied);

    rocksdb::WriteBatch regular_write_batch;
    regular_write_batch.SetFrontiers(&frontiers);
    regular_write_batch.SetDirectWriter(&batcher);
    RETURN_NOT_OK(regular_db_->Write(write_options(), &regular_write_batch));

    if (intents_write_batch.Count() != 0) {
      RETURN_NOT_OK(intents_db_->Write(write_options(), &intents_write_batch));
    }

    return Status::OK();
  }

  // Runs a foreground transactional intent batch through TransactionalWriter with a seeded
  // intra-transaction write ID counter, exactly like Tablet::WriteTransactionalBatch seeds it
  // from the participant's next_write_id. Applies through a no-op handler rather than a real
  // RocksDB write: a DirectWriter failure inside a DB write is cached as a background error
  // that fails the fixture's DB destructor at teardown.
  Status ApplyTransactionalBatch(
      const docdb::LWKeyValueWriteBatchPB& put_batch, HybridTime hybrid_time,
      const TransactionId& txn_id, IntraTxnWriteId start_write_id) {
    class NoopDirectWriteHandler : public rocksdb::DirectWriteHandler {
     public:
      std::pair<Slice, Slice> Put(
          const rocksdb::SliceParts& /* key */, const rocksdb::SliceParts& /* value */) override {
        return {};
      }
      void SingleDelete(const Slice& /* key */) override {}
    };

    TransactionalWriter writer(
        put_batch, hybrid_time, txn_id, IsolationLevel::SNAPSHOT_ISOLATION,
        dockv::PartialRangeKeyIntents::kTrue, /* replicated_batches_state= */ Slice(),
        start_write_id, /* applier= */ nullptr);
    NoopDirectWriteHandler handler;
    return writer.Apply(handler);
  }

  std::string GetEncodedHashPartitionKey(uint16_t hash) {
    dockv::KeyBytes encoded_key;
    dockv::DocKeyEncoderAfterTableIdStep(&encoded_key).Hash(
        hash, dockv::KeyEntryValues());
    return encoded_key.ToStringBuffer();
  }

  std::string GetEncodedHashPartitionKey(const std::string& key) {
    KeyBytes encoded_key;
    KeyEntryValue(key).AppendToKey(&encoded_key);

    return encoded_key.ToStringBuffer();
  }

  void AddApplyExternalTxn(
      docdb::LWKeyValueWriteBatchPB* put_batch, const TransactionId& txn_id, HybridTime commit_ht,
      const Slice& filter_start_key = "", const Slice& filter_end_key = "") {
    auto* apply_txn = put_batch->add_apply_external_transactions();
    apply_txn->dup_transaction_id(txn_id.AsSlice());
    apply_txn->set_commit_hybrid_time(commit_ht.ToUint64());
    apply_txn->dup_filter_start_key(filter_start_key);
    apply_txn->dup_filter_end_key(filter_end_key);
    apply_txn->set_filter_range_encoded(true);
  }

  void AddExternalIntentsWritePair(
      docdb::LWKeyValueWriteBatchPB* put_batch, const TransactionId& txn_id,
      SubTransactionId subtransaction_id, const std::vector<ExternalIntent>& intents,
      const Uuid& involved_tablet) {
    auto* write_pair = put_batch->add_write_pairs();
    auto [key, value] = ProcessExternalIntents(txn_id, subtransaction_id, intents, involved_tablet);
    write_pair->dup_key(key.AsSlice());
    write_pair->dup_value(value.AsSlice());
  }

  // Writes one column-keyed external intent (column_id 11) and applies it with `vector_indexes`
  // and `apply_to_storages`. Each CountingVectorIndex then reports whether it was fed.
  void ApplyExternalVectorColumnWrite(
      const DocVectorIndexesPtr& vector_indexes, const StorageSet& apply_to_storages,
      const char* txn_hex, uint16_t hash) {
    Uuid involved_tablet = CHECK_RESULT(Uuid::FromString(kTabletUUID));
    TransactionId txn = CHECK_RESULT(FullyDecodeTransactionId(txn_hex));
    const DocKey hk(hash, MakeKeyEntryValues("h1"));
    auto column_path = DocPath(hk.Encode(), KeyEntryValue::MakeColumnId(ColumnId(11)));

    const auto kBatchHT = 5000_usec_ht;
    const auto kWriteHT = 6000_usec_ht;

    docdb::LWKeyValueWriteBatchPB put_batch(&arena_);
    std::vector<ExternalIntent> intents = {
        {column_path, EncodeValue(QLValue::Primitive("vec"))}};
    AddExternalIntentsWritePair(&put_batch, txn, kMinSubTransactionId, intents, involved_tablet);
    CHECK_OK(SendWriteBatch(put_batch, kWriteHT, kBatchHT));

    put_batch.Clear();
    AddApplyExternalTxn(&put_batch, txn, kWriteHT);
    CHECK_OK(SendWriteBatch(put_batch, kWriteHT, kBatchHT, vector_indexes, apply_to_storages));
  }

  static std::shared_ptr<CountingVectorIndex> MakeCountingIndex(
      HybridTime hybrid_time = HybridTime::kMin) {
    return std::make_shared<CountingVectorIndex>(
        /* table_key_prefix = */ Slice(), ColumnId(11), hybrid_time, /* table_id= */ TableId());
  }

  // The vector column (column_id 11) of a hash partitioned row.
  static DocPath VectorColumnPath(int row) {
    const DocKey doc_key(static_cast<uint16_t>(row), MakeKeyEntryValues(Format("row$0", row)));
    return DocPath(doc_key.Encode(), KeyEntryValue::MakeColumnId(ColumnId(11)));
  }

  // Applies to the first vector index only. The regular bit is left clear, so the apply doesn't
  // also write the regular-DB reverse mapping, which would need a real encoded vector value; only
  // the vector feed is exercised.
  static StorageSet VectorIndexOnlyStorages() {
    StorageSet result;
    result.Resize(1);
    result.SetVectorIndex(0);
    return result;
  }

 protected:
  ThreadSafeArena arena_;
};

TEST_F(NonTransactionalBatchWriterTest, ForegroundIntraTxnWriteIdCapRejectsAtLimit) {
  // The always-on foreground cap: a transaction may never write an intent with an
  // intra-transaction write ID at or above kIntraTxnWriteIdLimit -- that range is reserved.
  // Without the cap the counter would cross into the reserved domain (and previously wrapped
  // silently at 2^32).
  const auto kWriteHT = 6000_usec_ht;
  const auto txn_id = ASSERT_RESULT(FullyDecodeTransactionId(kTxnId));

  docdb::LWKeyValueWriteBatchPB batch(&arena_);
  for (const auto* key : {"row1", "row2"}) {
    auto* write_pair = batch.add_write_pairs();
    write_pair->dup_key(DocKey(0, MakeKeyEntryValues(key)).Encode().AsSlice());
    write_pair->dup_value(EncodeValue(QLValue::Primitive("value")));
  }

  // Seeded fully below the limit, the batch is accepted.
  ASSERT_OK(ApplyTransactionalBatch(batch, kWriteHT, txn_id, /* start_write_id= */ 0));

  // The first pair consumes the last legal foreground write ID; the second must be rejected
  // instead of entering the reserved marked domain.
  const auto status = ApplyTransactionalBatch(
      batch, kWriteHT, txn_id, /* start_write_id= */ kIntraTxnWriteIdLimit - 1);
  ASSERT_TRUE(status.IsIllegalState()) << status;
  ASSERT_STR_CONTAINS(status.message().ToBuffer(), "intra-transaction write ID limit");
}

TEST_F(NonTransactionalBatchWriterTest, SimpleTransaction) {
  // Simple test where we write two batches of external intents, then apply them.
  // Ensure that we external intents are cleaned up after applying and that regulardb entries have
  // the proper write_ids.
  docdb::LWKeyValueWriteBatchPB put_batch(&arena_);

  const DocKey hk1(0, MakeKeyEntryValues("h1"));
  const DocKey hk2(1, MakeKeyEntryValues("h2"));
  const auto encoded_hk1 = hk1.Encode();
  const auto encoded_hk2 = hk2.Encode();
  Uuid involved_tablet = ASSERT_RESULT(Uuid::FromString(kTabletUUID));
  TransactionId txn1 = ASSERT_RESULT(FullyDecodeTransactionId(kTxnId));

  // Construct two batches of external intents.
  std::vector<ExternalIntent> intents = {
      {DocPath(encoded_hk1), EncodeValue(QLValue::Primitive("value1"))},
      {DocPath(encoded_hk2), EncodeValue(QLValue::Primitive("value2"))}};
  AddExternalIntentsWritePair(&put_batch, txn1, kMinSubTransactionId, intents, involved_tablet);

  // Second batch should end up overwriting the previous batch.
  intents = {
      {DocPath(encoded_hk1), EncodeValue(QLValue::Primitive("value3"))},
      {DocPath(encoded_hk2), EncodeValue(QLValue::Primitive("value4"))}};
  AddExternalIntentsWritePair(&put_batch, txn1, kMinSubTransactionId, intents, involved_tablet);

  const auto kBatchHT = 5000_usec_ht;
  const auto kWriteHT = 6000_usec_ht;
  // Write to intentsdb.
  ASSERT_OK(SendWriteBatch(put_batch, kWriteHT, kBatchHT));

  // Ensure that second batch has the correct write_id, as both batches share the same timestamp.
  ASSERT_DOC_DB_DEBUG_DUMP_STR_EQ(R"#(
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey(0x0000, ["h1"], []), []) -> "value1", \
    SubDocKey(DocKey(0x0001, ["h2"], []), []) -> "value2"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 1 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey(0x0000, ["h1"], []), []) -> "value3", \
    SubDocKey(DocKey(0x0001, ["h2"], []), []) -> "value4"]
    )#");

  // Send the apply transaction.
  put_batch.Clear();
  AddApplyExternalTxn(&put_batch, txn1, kWriteHT);
  ASSERT_OK(SendWriteBatch(put_batch, kWriteHT, kBatchHT));

  // Ensure intents are cleaned up and write_ids are correct.
  ASSERT_DOC_DB_DEBUG_DUMP_STR_EQ(R"#(
SubDocKey(DocKey(0x0000, ["h1"], []), [HT{ physical: 6000 w: 2 }]) -> "value3"
SubDocKey(DocKey(0x0000, ["h1"], []), [HT{ physical: 6000 }]) -> "value1"
SubDocKey(DocKey(0x0001, ["h2"], []), [HT{ physical: 6000 w: 3 }]) -> "value4"
SubDocKey(DocKey(0x0001, ["h2"], []), [HT{ physical: 6000 w: 1 }]) -> "value2"
    )#");
}

TEST_F(NonTransactionalBatchWriterTest, ApplyFilterOnHashExternalIntents) {
  // Test using the filter_start_key and filter_end_key of ApplyExternalTransactionPB on hashed
  // keys. Ensure that only the correct intents are applied.
  docdb::LWKeyValueWriteBatchPB put_batch(&arena_);
  Uuid hash_tablet = ASSERT_RESULT(Uuid::FromString(kTabletUUID));
  TransactionId txn1 = ASSERT_RESULT(FullyDecodeTransactionId(kTxnId));

  const int kNumKeys = 10;
  vector<KeyBytes> encoded_hash_keys;
  // Mimic xCluster and group each key in separate batches.
  for (int i = 0; i < kNumKeys; ++i) {
    const DocKey hk(i * 100, MakeKeyEntryValues(Format("h$0", i)));
    std::vector<ExternalIntent> intents = {
        {DocPath(hk.Encode()), EncodeValue(QLValue::Primitive(Format("value$0", 2 * i)))},
        {DocPath(hk.Encode()), EncodeValue(QLValue::Primitive(Format("value$0", 2 * i + 1)))}};
    AddExternalIntentsWritePair(&put_batch, txn1, kMinSubTransactionId, intents, hash_tablet);
  }

  // Write intents.
  const auto kBatchHT = 5000_usec_ht;
  const auto kWriteHT = 6000_usec_ht;
  ASSERT_OK(SendWriteBatch(put_batch, kWriteHT, kBatchHT));

  ASSERT_DOC_DB_DEBUG_DUMP_STR_EQ(R"#(
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey(0x0000, ["h0"], []), []) -> "value0", \
    SubDocKey(DocKey(0x0000, ["h0"], []), []) -> "value1"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 1 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey(0x0064, ["h1"], []), []) -> "value2", \
    SubDocKey(DocKey(0x0064, ["h1"], []), []) -> "value3"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 2 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey(0x00c8, ["h2"], []), []) -> "value4", \
    SubDocKey(DocKey(0x00c8, ["h2"], []), []) -> "value5"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 3 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey(0x012c, ["h3"], []), []) -> "value6", \
    SubDocKey(DocKey(0x012c, ["h3"], []), []) -> "value7"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 4 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey(0x0190, ["h4"], []), []) -> "value8", \
    SubDocKey(DocKey(0x0190, ["h4"], []), []) -> "value9"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 5 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey(0x01f4, ["h5"], []), []) -> "value10", \
    SubDocKey(DocKey(0x01f4, ["h5"], []), []) -> "value11"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 6 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey(0x0258, ["h6"], []), []) -> "value12", \
    SubDocKey(DocKey(0x0258, ["h6"], []), []) -> "value13"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 7 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey(0x02bc, ["h7"], []), []) -> "value14", \
    SubDocKey(DocKey(0x02bc, ["h7"], []), []) -> "value15"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 8 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey(0x0320, ["h8"], []), []) -> "value16", \
    SubDocKey(DocKey(0x0320, ["h8"], []), []) -> "value17"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 9 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey(0x0384, ["h9"], []), []) -> "value18", \
    SubDocKey(DocKey(0x0384, ["h9"], []), []) -> "value19"]
    )#");

  // Apply with a filter, [0,400).
  put_batch.Clear();
  AddApplyExternalTxn(
      &put_batch, txn1, kWriteHT, "", GetEncodedHashPartitionKey(400));
  ASSERT_OK(SendWriteBatch(put_batch, kWriteHT, kBatchHT));

  // Should apply the first 4 rows, and keep other the intents.
  ASSERT_DOC_DB_DEBUG_DUMP_STR_EQ(R"#(
SubDocKey(DocKey(0x0000, ["h0"], []), [HT{ physical: 6000 w: 1 }]) -> "value1"
SubDocKey(DocKey(0x0000, ["h0"], []), [HT{ physical: 6000 }]) -> "value0"
SubDocKey(DocKey(0x0064, ["h1"], []), [HT{ physical: 6000 w: 3 }]) -> "value3"
SubDocKey(DocKey(0x0064, ["h1"], []), [HT{ physical: 6000 w: 2 }]) -> "value2"
SubDocKey(DocKey(0x00c8, ["h2"], []), [HT{ physical: 6000 w: 5 }]) -> "value5"
SubDocKey(DocKey(0x00c8, ["h2"], []), [HT{ physical: 6000 w: 4 }]) -> "value4"
SubDocKey(DocKey(0x012c, ["h3"], []), [HT{ physical: 6000 w: 7 }]) -> "value7"
SubDocKey(DocKey(0x012c, ["h3"], []), [HT{ physical: 6000 w: 6 }]) -> "value6"
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 4 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey(0x0190, ["h4"], []), []) -> "value8", \
    SubDocKey(DocKey(0x0190, ["h4"], []), []) -> "value9"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 5 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey(0x01f4, ["h5"], []), []) -> "value10", \
    SubDocKey(DocKey(0x01f4, ["h5"], []), []) -> "value11"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 6 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey(0x0258, ["h6"], []), []) -> "value12", \
    SubDocKey(DocKey(0x0258, ["h6"], []), []) -> "value13"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 7 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey(0x02bc, ["h7"], []), []) -> "value14", \
    SubDocKey(DocKey(0x02bc, ["h7"], []), []) -> "value15"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 8 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey(0x0320, ["h8"], []), []) -> "value16", \
    SubDocKey(DocKey(0x0320, ["h8"], []), []) -> "value17"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 9 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey(0x0384, ["h9"], []), []) -> "value18", \
    SubDocKey(DocKey(0x0384, ["h9"], []), []) -> "value19"]
    )#");

  // Apply with a filter, [700, "").
  put_batch.Clear();
  AddApplyExternalTxn(
      &put_batch, txn1, kWriteHT, GetEncodedHashPartitionKey(700), "");
  ASSERT_OK(SendWriteBatch(put_batch, kWriteHT, kBatchHT));
  ASSERT_DOC_DB_DEBUG_DUMP_STR_EQ(R"#(
SubDocKey(DocKey(0x0000, ["h0"], []), [HT{ physical: 6000 w: 1 }]) -> "value1"
SubDocKey(DocKey(0x0000, ["h0"], []), [HT{ physical: 6000 }]) -> "value0"
SubDocKey(DocKey(0x0064, ["h1"], []), [HT{ physical: 6000 w: 3 }]) -> "value3"
SubDocKey(DocKey(0x0064, ["h1"], []), [HT{ physical: 6000 w: 2 }]) -> "value2"
SubDocKey(DocKey(0x00c8, ["h2"], []), [HT{ physical: 6000 w: 5 }]) -> "value5"
SubDocKey(DocKey(0x00c8, ["h2"], []), [HT{ physical: 6000 w: 4 }]) -> "value4"
SubDocKey(DocKey(0x012c, ["h3"], []), [HT{ physical: 6000 w: 7 }]) -> "value7"
SubDocKey(DocKey(0x012c, ["h3"], []), [HT{ physical: 6000 w: 6 }]) -> "value6"
SubDocKey(DocKey(0x02bc, ["h7"], []), [HT{ physical: 6000 w: 1 }]) -> "value15"
SubDocKey(DocKey(0x02bc, ["h7"], []), [HT{ physical: 6000 }]) -> "value14"
SubDocKey(DocKey(0x0320, ["h8"], []), [HT{ physical: 6000 w: 3 }]) -> "value17"
SubDocKey(DocKey(0x0320, ["h8"], []), [HT{ physical: 6000 w: 2 }]) -> "value16"
SubDocKey(DocKey(0x0384, ["h9"], []), [HT{ physical: 6000 w: 5 }]) -> "value19"
SubDocKey(DocKey(0x0384, ["h9"], []), [HT{ physical: 6000 w: 4 }]) -> "value18"
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 4 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey(0x0190, ["h4"], []), []) -> "value8", \
    SubDocKey(DocKey(0x0190, ["h4"], []), []) -> "value9"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 5 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey(0x01f4, ["h5"], []), []) -> "value10", \
    SubDocKey(DocKey(0x01f4, ["h5"], []), []) -> "value11"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 6 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey(0x0258, ["h6"], []), []) -> "value12", \
    SubDocKey(DocKey(0x0258, ["h6"], []), []) -> "value13"]
    )#");

  // Apply remaining section. There should be no intents remaining in the end.
  put_batch.Clear();
  AddApplyExternalTxn(
      &put_batch, txn1, kWriteHT, GetEncodedHashPartitionKey(400),
      GetEncodedHashPartitionKey(700));
  ASSERT_OK(SendWriteBatch(put_batch, kWriteHT, kBatchHT));
  ASSERT_DOC_DB_DEBUG_DUMP_STR_EQ(R"#(
SubDocKey(DocKey(0x0000, ["h0"], []), [HT{ physical: 6000 w: 1 }]) -> "value1"
SubDocKey(DocKey(0x0000, ["h0"], []), [HT{ physical: 6000 }]) -> "value0"
SubDocKey(DocKey(0x0064, ["h1"], []), [HT{ physical: 6000 w: 3 }]) -> "value3"
SubDocKey(DocKey(0x0064, ["h1"], []), [HT{ physical: 6000 w: 2 }]) -> "value2"
SubDocKey(DocKey(0x00c8, ["h2"], []), [HT{ physical: 6000 w: 5 }]) -> "value5"
SubDocKey(DocKey(0x00c8, ["h2"], []), [HT{ physical: 6000 w: 4 }]) -> "value4"
SubDocKey(DocKey(0x012c, ["h3"], []), [HT{ physical: 6000 w: 7 }]) -> "value7"
SubDocKey(DocKey(0x012c, ["h3"], []), [HT{ physical: 6000 w: 6 }]) -> "value6"
SubDocKey(DocKey(0x0190, ["h4"], []), [HT{ physical: 6000 w: 1 }]) -> "value9"
SubDocKey(DocKey(0x0190, ["h4"], []), [HT{ physical: 6000 }]) -> "value8"
SubDocKey(DocKey(0x01f4, ["h5"], []), [HT{ physical: 6000 w: 3 }]) -> "value11"
SubDocKey(DocKey(0x01f4, ["h5"], []), [HT{ physical: 6000 w: 2 }]) -> "value10"
SubDocKey(DocKey(0x0258, ["h6"], []), [HT{ physical: 6000 w: 5 }]) -> "value13"
SubDocKey(DocKey(0x0258, ["h6"], []), [HT{ physical: 6000 w: 4 }]) -> "value12"
SubDocKey(DocKey(0x02bc, ["h7"], []), [HT{ physical: 6000 w: 1 }]) -> "value15"
SubDocKey(DocKey(0x02bc, ["h7"], []), [HT{ physical: 6000 }]) -> "value14"
SubDocKey(DocKey(0x0320, ["h8"], []), [HT{ physical: 6000 w: 3 }]) -> "value17"
SubDocKey(DocKey(0x0320, ["h8"], []), [HT{ physical: 6000 w: 2 }]) -> "value16"
SubDocKey(DocKey(0x0384, ["h9"], []), [HT{ physical: 6000 w: 5 }]) -> "value19"
SubDocKey(DocKey(0x0384, ["h9"], []), [HT{ physical: 6000 w: 4 }]) -> "value18"
    )#");
}

// A split child keeps only the intents that a later apply to it still needs.
TEST_F(NonTransactionalBatchWriterTest, ApplyExternalIntentsWithinKeyBounds) {
  docdb::LWKeyValueWriteBatchPB put_batch(&arena_);
  Uuid tablet = ASSERT_RESULT(Uuid::FromString(kTabletUUID));
  TransactionId txn = ASSERT_RESULT(FullyDecodeTransactionId(kTxnId));

  // One batch per key, as xCluster writes them.
  for (int hash : {0, 300, 700}) {
    const DocKey hk(hash, MakeKeyEntryValues(Format("h$0", hash)));
    std::vector<ExternalIntent> intents = {
        {DocPath(hk.Encode()), EncodeValue(QLValue::Primitive(Format("value$0", hash)))}};
    AddExternalIntentsWritePair(&put_batch, txn, kMinSubTransactionId, intents, tablet);
  }
  const auto kBatchHT = 5000_usec_ht;
  const auto kWriteHT = 6000_usec_ht;
  ASSERT_OK(SendWriteBatch(put_batch, kWriteHT, kBatchHT));

  // The child holds [0, 400). The first producer tablet holds [0, 200): the key at 300 waits for
  // the apply of the other producer tablet, and the key at 700 belongs to the other child.
  const KeyBounds key_bounds("", GetEncodedHashPartitionKey(400));
  auto apply = [&](const std::string& filter_start_key, const std::string& filter_end_key) {
    put_batch.Clear();
    AddApplyExternalTxn(&put_batch, txn, kWriteHT, filter_start_key, filter_end_key);
    return SendWriteBatch(
        put_batch, kWriteHT, kBatchHT, /* vector_indexes= */ nullptr, StorageSet::All(),
        TableType::PGSQL_TABLE_TYPE, /* can_advance_intents_flush_op_id= */ nullptr,
        XClusterTargetApplied::kFalse, key_bounds);
  };
  ASSERT_OK(apply("", GetEncodedHashPartitionKey(200)));
  ASSERT_DOC_DB_DEBUG_DUMP_STR_EQ(R"#(
SubDocKey(DocKey(0x0000, ["h0"], []), [HT{ physical: 6000 }]) -> "value0"
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 1 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey(0x012c, ["h300"], []), []) -> "value300"]
    )#");

  ASSERT_OK(apply(GetEncodedHashPartitionKey(200), ""));
  ASSERT_DOC_DB_DEBUG_DUMP_STR_EQ(R"#(
SubDocKey(DocKey(0x0000, ["h0"], []), [HT{ physical: 6000 }]) -> "value0"
SubDocKey(DocKey(0x012c, ["h300"], []), [HT{ physical: 6000 }]) -> "value300"
    )#");
}

TEST_F(NonTransactionalBatchWriterTest, ApplyFilterOnRangedExternalIntents) {
  // Test using the filter_start_key and filter_end_key of ApplyExternalTransactionPB on ranged
  // keys. Ensure that only the correct intents are applied.
  docdb::LWKeyValueWriteBatchPB put_batch(&arena_);
  Uuid range_tablet = ASSERT_RESULT(Uuid::FromString(kTabletUUID));
  TransactionId txn1 = ASSERT_RESULT(FullyDecodeTransactionId(kTxnId));

  const int kNumKeys = 10;
  // Mimic xCluster and group each key in separate batches.
  for (int i = 0; i < kNumKeys; ++i) {
    const DocKey rk(MakeKeyEntryValues(Format("r$0", i)));
    std::vector<ExternalIntent> intents = {
        {DocPath(rk.Encode()), EncodeValue(QLValue::Primitive(Format("value$0", 2 * i)))},
        {DocPath(rk.Encode()), EncodeValue(QLValue::Primitive(Format("value$0", 2 * i + 1)))}};
    AddExternalIntentsWritePair(&put_batch, txn1, kMinSubTransactionId, intents, range_tablet);
  }

  // Write intents.
  const auto kBatchHT = 5000_usec_ht;
  const auto kWriteHT = 6000_usec_ht;
  ASSERT_OK(SendWriteBatch(put_batch, kWriteHT, kBatchHT));

  ASSERT_DOC_DB_DEBUG_DUMP_STR_EQ(R"#(
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey([], ["r0"]), []) -> "value0", \
    SubDocKey(DocKey([], ["r0"]), []) -> "value1"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 1 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey([], ["r1"]), []) -> "value2", \
    SubDocKey(DocKey([], ["r1"]), []) -> "value3"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 2 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey([], ["r2"]), []) -> "value4", \
    SubDocKey(DocKey([], ["r2"]), []) -> "value5"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 3 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey([], ["r3"]), []) -> "value6", \
    SubDocKey(DocKey([], ["r3"]), []) -> "value7"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 4 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey([], ["r4"]), []) -> "value8", \
    SubDocKey(DocKey([], ["r4"]), []) -> "value9"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 5 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey([], ["r5"]), []) -> "value10", \
    SubDocKey(DocKey([], ["r5"]), []) -> "value11"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 6 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey([], ["r6"]), []) -> "value12", \
    SubDocKey(DocKey([], ["r6"]), []) -> "value13"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 7 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey([], ["r7"]), []) -> "value14", \
    SubDocKey(DocKey([], ["r7"]), []) -> "value15"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 8 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey([], ["r8"]), []) -> "value16", \
    SubDocKey(DocKey([], ["r8"]), []) -> "value17"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 9 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey([], ["r9"]), []) -> "value18", \
    SubDocKey(DocKey([], ["r9"]), []) -> "value19"]
    )#");

  // Apply with a filter, [0,r4).
  put_batch.Clear();
  AddApplyExternalTxn(&put_batch, txn1, kWriteHT, "", GetEncodedHashPartitionKey("r4"));
  ASSERT_OK(SendWriteBatch(put_batch, kWriteHT, kBatchHT));

  // Should apply the first 4 rows, and keep the other intents.
  ASSERT_DOC_DB_DEBUG_DUMP_STR_EQ(R"#(
SubDocKey(DocKey([], ["r0"]), [HT{ physical: 6000 w: 1 }]) -> "value1"
SubDocKey(DocKey([], ["r0"]), [HT{ physical: 6000 }]) -> "value0"
SubDocKey(DocKey([], ["r1"]), [HT{ physical: 6000 w: 3 }]) -> "value3"
SubDocKey(DocKey([], ["r1"]), [HT{ physical: 6000 w: 2 }]) -> "value2"
SubDocKey(DocKey([], ["r2"]), [HT{ physical: 6000 w: 5 }]) -> "value5"
SubDocKey(DocKey([], ["r2"]), [HT{ physical: 6000 w: 4 }]) -> "value4"
SubDocKey(DocKey([], ["r3"]), [HT{ physical: 6000 w: 7 }]) -> "value7"
SubDocKey(DocKey([], ["r3"]), [HT{ physical: 6000 w: 6 }]) -> "value6"
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 4 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey([], ["r4"]), []) -> "value8", \
    SubDocKey(DocKey([], ["r4"]), []) -> "value9"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 5 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey([], ["r5"]), []) -> "value10", \
    SubDocKey(DocKey([], ["r5"]), []) -> "value11"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 6 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey([], ["r6"]), []) -> "value12", \
    SubDocKey(DocKey([], ["r6"]), []) -> "value13"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 7 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey([], ["r7"]), []) -> "value14", \
    SubDocKey(DocKey([], ["r7"]), []) -> "value15"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 8 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey([], ["r8"]), []) -> "value16", \
    SubDocKey(DocKey([], ["r8"]), []) -> "value17"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 9 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey([], ["r9"]), []) -> "value18", \
    SubDocKey(DocKey([], ["r9"]), []) -> "value19"]
    )#");

  // Apply with a filter, [r7, "").
  put_batch.Clear();
  AddApplyExternalTxn(&put_batch, txn1, kWriteHT, GetEncodedHashPartitionKey("r7"), "");
  ASSERT_OK(SendWriteBatch(put_batch, kWriteHT, kBatchHT));
  ASSERT_DOC_DB_DEBUG_DUMP_STR_EQ(R"#(
SubDocKey(DocKey([], ["r0"]), [HT{ physical: 6000 w: 1 }]) -> "value1"
SubDocKey(DocKey([], ["r0"]), [HT{ physical: 6000 }]) -> "value0"
SubDocKey(DocKey([], ["r1"]), [HT{ physical: 6000 w: 3 }]) -> "value3"
SubDocKey(DocKey([], ["r1"]), [HT{ physical: 6000 w: 2 }]) -> "value2"
SubDocKey(DocKey([], ["r2"]), [HT{ physical: 6000 w: 5 }]) -> "value5"
SubDocKey(DocKey([], ["r2"]), [HT{ physical: 6000 w: 4 }]) -> "value4"
SubDocKey(DocKey([], ["r3"]), [HT{ physical: 6000 w: 7 }]) -> "value7"
SubDocKey(DocKey([], ["r3"]), [HT{ physical: 6000 w: 6 }]) -> "value6"
SubDocKey(DocKey([], ["r7"]), [HT{ physical: 6000 w: 1 }]) -> "value15"
SubDocKey(DocKey([], ["r7"]), [HT{ physical: 6000 }]) -> "value14"
SubDocKey(DocKey([], ["r8"]), [HT{ physical: 6000 w: 3 }]) -> "value17"
SubDocKey(DocKey([], ["r8"]), [HT{ physical: 6000 w: 2 }]) -> "value16"
SubDocKey(DocKey([], ["r9"]), [HT{ physical: 6000 w: 5 }]) -> "value19"
SubDocKey(DocKey([], ["r9"]), [HT{ physical: 6000 w: 4 }]) -> "value18"
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 4 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey([], ["r4"]), []) -> "value8", \
    SubDocKey(DocKey([], ["r4"]), []) -> "value9"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 5 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey([], ["r5"]), []) -> "value10", \
    SubDocKey(DocKey([], ["r5"]), []) -> "value11"]
TXN EXT 30303030-3030-3030-3030-303030303031 HT{ physical: 5000 w: 6 } -> \
    IT 03e99a3f0a8bb38b4944a75e911d3e4c [\
    SubDocKey(DocKey([], ["r6"]), []) -> "value12", \
    SubDocKey(DocKey([], ["r6"]), []) -> "value13"]
    )#");

  // Apply remaining section. All intents should be cleaned up.
  put_batch.Clear();
  AddApplyExternalTxn(
      &put_batch, txn1, kWriteHT, GetEncodedHashPartitionKey("r4"),
      GetEncodedHashPartitionKey("r7"));
  ASSERT_OK(SendWriteBatch(put_batch, kWriteHT, kBatchHT));
  ASSERT_DOC_DB_DEBUG_DUMP_STR_EQ(R"#(
SubDocKey(DocKey([], ["r0"]), [HT{ physical: 6000 w: 1 }]) -> "value1"
SubDocKey(DocKey([], ["r0"]), [HT{ physical: 6000 }]) -> "value0"
SubDocKey(DocKey([], ["r1"]), [HT{ physical: 6000 w: 3 }]) -> "value3"
SubDocKey(DocKey([], ["r1"]), [HT{ physical: 6000 w: 2 }]) -> "value2"
SubDocKey(DocKey([], ["r2"]), [HT{ physical: 6000 w: 5 }]) -> "value5"
SubDocKey(DocKey([], ["r2"]), [HT{ physical: 6000 w: 4 }]) -> "value4"
SubDocKey(DocKey([], ["r3"]), [HT{ physical: 6000 w: 7 }]) -> "value7"
SubDocKey(DocKey([], ["r3"]), [HT{ physical: 6000 w: 6 }]) -> "value6"
SubDocKey(DocKey([], ["r4"]), [HT{ physical: 6000 w: 1 }]) -> "value9"
SubDocKey(DocKey([], ["r4"]), [HT{ physical: 6000 }]) -> "value8"
SubDocKey(DocKey([], ["r5"]), [HT{ physical: 6000 w: 3 }]) -> "value11"
SubDocKey(DocKey([], ["r5"]), [HT{ physical: 6000 w: 2 }]) -> "value10"
SubDocKey(DocKey([], ["r6"]), [HT{ physical: 6000 w: 5 }]) -> "value13"
SubDocKey(DocKey([], ["r6"]), [HT{ physical: 6000 w: 4 }]) -> "value12"
SubDocKey(DocKey([], ["r7"]), [HT{ physical: 6000 w: 1 }]) -> "value15"
SubDocKey(DocKey([], ["r7"]), [HT{ physical: 6000 }]) -> "value14"
SubDocKey(DocKey([], ["r8"]), [HT{ physical: 6000 w: 3 }]) -> "value17"
SubDocKey(DocKey([], ["r8"]), [HT{ physical: 6000 w: 2 }]) -> "value16"
SubDocKey(DocKey([], ["r9"]), [HT{ physical: 6000 w: 5 }]) -> "value19"
SubDocKey(DocKey([], ["r9"]), [HT{ physical: 6000 w: 4 }]) -> "value18"
    )#");
}

// GH#40625: the deletions of an xCluster target are stored at the local batch hybrid time, both for
// a plain write and for the external intents of a transaction, while their rows keep the source
// hybrid time. A source time could be below the deletions cutoff of a past compaction.
TEST_F(NonTransactionalBatchWriterTest, VectorDeletionsAtBatchHybridTime) {
  const Uuid involved_tablet = ASSERT_RESULT(Uuid::FromString(kTabletUUID));
  const auto txn = ASSERT_RESULT(FullyDecodeTransactionId(kTxnId));
  const auto kSourceHT = 6000_usec_ht;
  const auto kBatchHT = 9000_usec_ht;
  const auto vector_id1 = ASSERT_RESULT(vector_index::VectorIdFromString(
      "10000000-2000-3000-4000-000000000001"));
  const auto vector_id2 = ASSERT_RESULT(vector_index::VectorIdFromString(
      "10000000-2000-3000-4000-000000000002"));

  auto index = MakeCountingIndex();
  auto indexes = std::make_shared<DocVectorIndexes>();
  indexes->push_back(index);
  auto send = [&](const docdb::LWKeyValueWriteBatchPB& put_batch) {
    return SendWriteBatch(
        put_batch, kSourceHT, kBatchHT, indexes, VectorIndexOnlyStorages(),
        TableType::PGSQL_TABLE_TYPE, /* can_advance_intents_flush_op_id= */ nullptr,
        XClusterTargetApplied::kTrue);
  };

  docdb::LWKeyValueWriteBatchPB put_batch(&arena_);
  put_batch.dup_delete_vector_ids(vector_id1.AsSlice());
  ASSERT_OK(send(put_batch));

  // The consumer appends the deleted vector ids of the external intents after their key-value
  // pairs.
  put_batch.Clear();
  auto [key, value] = ProcessExternalIntents(
      txn, kMinSubTransactionId,
      {{VectorColumnPath(0), EncodeValue(QLValue::Primitive("vec"))}}, involved_tablet);
  value.Append(vector_id2.AsSlice());
  auto* write_pair = put_batch.add_write_pairs();
  write_pair->dup_key(key.AsSlice());
  write_pair->dup_value(value.AsSlice());
  ASSERT_OK(SendWriteBatch(put_batch, kSourceHT, kBatchHT));
  put_batch.Clear();
  AddApplyExternalTxn(&put_batch, txn, kSourceHT);
  ASSERT_OK(send(put_batch));

  const auto& deletions = index->deletions();
  ASSERT_EQ(deletions.size(), 2) << AsString(deletions);
  ASSERT_EQ(deletions[0].vector_id, vector_id1);
  ASSERT_EQ(deletions[0].hybrid_time, kBatchHT);
  ASSERT_EQ(deletions[1].vector_id, vector_id2);
  ASSERT_EQ(deletions[1].hybrid_time, kBatchHT);
}

// GH#31899: the fused external apply honors the vector-index bit of apply_to_storages.
// On bootstrap replay, a vector index already durably flushed past the op has its bit cleared and
// must NOT be re-fed; an index whose bit is set (online apply, or a lagging index on replay) is fed
// as before. This drives NonTransactionalBatchWriter directly with the StorageSet, so it exercises
// the gating deterministically -- no cluster, restart, or intents-lag timing involved.
TEST_F(NonTransactionalBatchWriterTest, ExternalApplyGatesVectorIndexFeed) {
  // Applies one column-keyed external write (column_id 11) to a vector-indexed table with the given
  // StorageSet, and returns how many entries the external apply fed into the vector index.
  auto fed_entries = [&](const StorageSet& apply_to_storages, const char* txn_hex,
                         uint16_t hash) -> size_t {
    auto index = MakeCountingIndex();
    auto indexes = std::make_shared<DocVectorIndexes>();
    indexes->push_back(index);
    ApplyExternalVectorColumnWrite(indexes, apply_to_storages, txn_hex, hash);
    return index->inserted_entries();
  };

  // Vector-index bit clear (already flushed past this op) -> the apply must skip the vector feed.
  // The regular bit is left clear too, so the apply doesn't also write the regular-DB reverse
  // mapping (which would require a real encoded vector value); this isolates the vector-feed gate.
  StorageSet vector_flushed;
  vector_flushed.Resize(1);
  EXPECT_EQ(fed_entries(vector_flushed, "0000000000000001", 0), 0)
      << "External apply re-fed a vector index whose bit was clear (already durably flushed).";

  // Vector-index bit set (lagging index) -> the apply feeds the vector index.
  EXPECT_EQ(fed_entries(VectorIndexOnlyStorages(), "0000000000000002", 100), 1)
      << "External apply did not feed a vector index whose bit was set.";
}

// GH#33923: StorageSet used to be a std::bitset<64> -- bit 0 for the regular DB, bit 1 + i for
// vector index i -- so a tablet could address only 63 vector indexes, and the writer threw
// std::out_of_range for the 64th. Every index matches the written column, so every index must be
// fed exactly once.
TEST_F(NonTransactionalBatchWriterTest, StorageSetAddresses64VectorIndexes) {
  constexpr size_t kNumIndexes = 64;
  auto indexes = std::make_shared<DocVectorIndexes>();
  std::vector<std::shared_ptr<CountingVectorIndex>> counting;
  for (size_t i = 0; i != kNumIndexes; ++i) {
    counting.push_back(MakeCountingIndex());
    indexes->push_back(counting.back());
  }

  // The regular bit is left clear, so the apply doesn't also write the regular-DB reverse mapping,
  // which would need a real encoded vector value; only the vector feed is exercised.
  StorageSet apply_to_storages;
  apply_to_storages.Resize(kNumIndexes);
  for (size_t i = 0; i != kNumIndexes; ++i) {
    apply_to_storages.SetVectorIndex(i);
  }
  ApplyExternalVectorColumnWrite(indexes, apply_to_storages, "0000000000000001", 0);

  for (size_t i = 0; i != kNumIndexes; ++i) {
    EXPECT_EQ(counting[i]->inserted_entries(), 1) << "Vector index " << i;
  }
}

namespace {

std::string EncodeTableOwnedVectorColumnValue(
    const vector_index::VectorId& id, Slice vector_binary_value = {}) {
  LWQLValuePB ql_value(nullptr);
  ql_value.ref_binary_value(vector_binary_value);
  dockv::DocVectorValue doc_vector_value(dockv::VectorValueFormat::kTyped, ql_value, id);
  std::string out;
  doc_vector_value.EncodeTo(&out);
  return out;
}

KeyBytes EncodeDocPathKey(const DocPath& doc_path) {
  KeyBytes encoded_key(doc_path.encoded_doc_key().AsSlice());
  for (size_t i = 0; i < doc_path.num_subkeys(); ++i) {
    doc_path.subkey(i).AppendToKey(&encoded_key);
  }
  return encoded_key;
}

}  // namespace

// GH#32310: YSQL single-shard fast path applies via NonTransactionalBatchWriter without intents.
// Table-owned reverse mapping must be written for column-keyed vector values, and delete_vector_ids
// must tombstone obsolete vector ids.
TEST_F(NonTransactionalBatchWriterTest, FastPathVectorReverseMapping) {
  const auto vector_id = ASSERT_RESULT(vector_index::VectorIdFromString(
      "10000000-2000-3000-4000-000000000001"));

  const DocKey doc_key(MakeKeyEntryValues("row1"));
  const auto column_path = DocPath(doc_key.Encode(), KeyEntryValue::MakeColumnId(ColumnId(11)));
  const auto encoded_key = EncodeDocPathKey(column_path);
  const auto encoded_value = EncodeTableOwnedVectorColumnValue(vector_id);

  const auto kWriteHT = 6000_usec_ht;
  const auto kBatchHT = 5000_usec_ht;

  docdb::LWKeyValueWriteBatchPB put_batch(&arena_);
  auto* write_pair = put_batch.add_write_pairs();
  write_pair->dup_key(encoded_key.AsSlice());
  write_pair->dup_value(encoded_value);
  ASSERT_OK(SendWriteBatch(put_batch, kWriteHT, kBatchHT));

  ASSERT_DOC_DB_DEBUG_DUMP_STR_EQ(R"#(
MetaKey(VectorId(10000000-2000-3000-4000-000000000001), [HT{ physical: 6000 }]) -> \
    SubDocKey(DocKey([], ["row1"]), [ColumnId(11)])
SubDocKey(DocKey([], ["row1"]), [ColumnId(11); HT{ physical: 6000 }]) -> \
    VECTOR_DATA(561000000020003000400000000000000111)
  )#");

  put_batch.Clear();
  put_batch.dup_delete_vector_ids(vector_id.AsSlice());
  ASSERT_OK(SendWriteBatch(put_batch, 7000_usec_ht, 6500_usec_ht));

  ASSERT_DOC_DB_DEBUG_DUMP_STR_EQ(R"#(
MetaKey(VectorId(10000000-2000-3000-4000-000000000001), [HT{ physical: 7000 }]) -> DEL
MetaKey(VectorId(10000000-2000-3000-4000-000000000001), [HT{ physical: 6000 }]) -> \
    SubDocKey(DocKey([], ["row1"]), [ColumnId(11)])
SubDocKey(DocKey([], ["row1"]), [ColumnId(11); HT{ physical: 6000 }]) -> \
    VECTOR_DATA(561000000020003000400000000000000111)
  )#");
}

// GH#32556: xCluster direct (non-transactional) apply writes every row at the producer hybrid time
// of its own record, while the request's write hybrid time is the time of the first record only.
// The table-owned reverse mapping must be written at the row's hybrid time. Otherwise a read in
// between sees the reverse mapping without the row version it points at, while a vector search
// takes the mapping as proof that the row exists and holds the vector. The vector index feed must
// be gated by the row's hybrid time too: a deactivated index must not get rows written after its
// cutoff.
TEST_F(NonTransactionalBatchWriterTest, ExternalWriteVectorReverseMappingHybridTime) {
  const auto vector_id1 = ASSERT_RESULT(vector_index::VectorIdFromString(
      "10000000-2000-3000-4000-000000000001"));
  const auto vector_id2 = ASSERT_RESULT(vector_index::VectorIdFromString(
      "10000000-2000-3000-4000-000000000002"));

  const auto kFirstRecordHT = 6000_usec_ht;
  const auto kSecondRecordHT = 6500_usec_ht;
  const auto kBatchHT = 9000_usec_ht;
  const auto kIndexDeactivatedHT = 6200_usec_ht;

  auto index = MakeCountingIndex();
  index->SetDeactivatedHybridTime(kIndexDeactivatedHT);
  auto indexes = std::make_shared<DocVectorIndexes>();
  indexes->push_back(index);

  docdb::LWKeyValueWriteBatchPB put_batch(&arena_);
  auto add_external_write = [&put_batch](
      const std::string& row, const vector_index::VectorId& vector_id, HybridTime ht) {
    const DocKey doc_key(MakeKeyEntryValues(row));
    auto* write_pair = put_batch.add_write_pairs();
    write_pair->dup_key(EncodeDocPathKey(
        DocPath(doc_key.Encode(), KeyEntryValue::MakeColumnId(ColumnId(11)))).AsSlice());
    write_pair->dup_value(EncodeTableOwnedVectorColumnValue(vector_id));
    write_pair->set_external_hybrid_time(ht.ToUint64());
  };
  add_external_write("row1", vector_id1, kFirstRecordHT);
  add_external_write("row2", vector_id2, kSecondRecordHT);
  ASSERT_OK(SendWriteBatch(
      put_batch, kFirstRecordHT, kBatchHT, indexes, StorageSet::All(), TableType::PGSQL_TABLE_TYPE,
      /* can_advance_intents_flush_op_id= */ nullptr, XClusterTargetApplied::kTrue));

  // Only row1 is written before the index was deactivated.
  EXPECT_EQ(index->inserted_entries(), 1);

  ASSERT_DOC_DB_DEBUG_DUMP_STR_EQ(R"#(
MetaKey(VectorId(10000000-2000-3000-4000-000000000001), [HT{ physical: 6000 }]) -> \
    SubDocKey(DocKey([], ["row1"]), [ColumnId(11)])
MetaKey(VectorId(10000000-2000-3000-4000-000000000002), [HT{ physical: 6500 w: 1 }]) -> \
    SubDocKey(DocKey([], ["row2"]), [ColumnId(11)])
SubDocKey(DocKey([], ["row1"]), [ColumnId(11); HT{ physical: 6000 }]) -> \
    VECTOR_DATA(561000000020003000400000000000000111)
SubDocKey(DocKey([], ["row2"]), [ColumnId(11); HT{ physical: 6500 w: 1 }]) -> \
    VECTOR_DATA(561000000020003000400000000000000211)
  )#");
}

// GH#32694: whenever the writer fills the intents write batch, it must clear the tablet's
// can_advance_intents_flush_op_id_.
TEST_F(NonTransactionalBatchWriterTest, ClearsCanAdvanceIntentsFlushOpId) {
  const Uuid involved_tablet = ASSERT_RESULT(Uuid::FromString(kTabletUUID));
  const TransactionId txn = ASSERT_RESULT(FullyDecodeTransactionId(kTxnId));
  const DocKey doc_key(MakeKeyEntryValues("row1"));
  const auto kBatchHT = 5000_usec_ht;
  const auto kWriteHT = 6000_usec_ht;

  std::atomic<bool> can_advance{true};

  // A batch that writes nothing to the intents db leaves the flag alone.
  docdb::LWKeyValueWriteBatchPB put_batch(&arena_);
  auto* write_pair = put_batch.add_write_pairs();
  write_pair->dup_key(
      EncodeDocPathKey(
          DocPath(doc_key.Encode(), KeyEntryValue::MakeColumnId(ColumnId(11)))).AsSlice());
  write_pair->dup_value(EncodeValue(QLValue::Primitive("value1")));
  ASSERT_OK(SendWriteBatch(
      put_batch, kWriteHT, kBatchHT, /* vector_indexes= */ nullptr, StorageSet::All(),
      TableType::PGSQL_TABLE_TYPE, &can_advance));
  ASSERT_TRUE(can_advance.load());

  // External intents are Put into the intents write batch (AddEntryToWriteBatch).
  put_batch.Clear();
  std::vector<ExternalIntent> intents = {
      {DocPath(doc_key.Encode()), EncodeValue(QLValue::Primitive("value2"))}};
  AddExternalIntentsWritePair(&put_batch, txn, kMinSubTransactionId, intents, involved_tablet);
  ASSERT_OK(SendWriteBatch(
      put_batch, kWriteHT, kBatchHT, /* vector_indexes= */ nullptr, StorageSet::All(),
      TableType::PGSQL_TABLE_TYPE, &can_advance));
  ASSERT_FALSE(can_advance.load());

  // Applying them SingleDeletes those intents into the intents write batch
  // (PrepareApplyExternalIntents).
  can_advance.store(true);
  put_batch.Clear();
  AddApplyExternalTxn(&put_batch, txn, kWriteHT);
  ASSERT_OK(SendWriteBatch(
      put_batch, kWriteHT, kBatchHT, /* vector_indexes= */ nullptr, StorageSet::All(),
      TableType::PGSQL_TABLE_TYPE, &can_advance));
  ASSERT_FALSE(can_advance.load());
}

// GH#35538: an xCluster target write carries no table_schema_version, so only the batch writer
// puts the schema versions of its packed rows into the frontiers, which packing GC reads.
TEST_F(NonTransactionalBatchWriterTest, PackedRowSchemaVersionReachesFrontiers) {
  const Uuid involved_tablet = ASSERT_RESULT(Uuid::FromString(kTabletUUID));
  const TransactionId txn = ASSERT_RESULT(FullyDecodeTransactionId(kTxnId));
  const DocKey doc_key(MakeKeyEntryValues("row1"));
  const auto kBatchHT = 5000_usec_ht;
  const auto kWriteHT = 6000_usec_ht;

  // Only the packed row header is read on the write path.
  auto packed_row = [](SchemaVersion version) {
    std::string result(1, dockv::ValueEntryTypeAsChar::kPackedRowV1);
    FastAppendUnsignedVarInt(version, &result);
    return result;
  };
  auto smallest_schema_versions = [this] {
    CotableSchemaVersionMap result;
    auto smallest = regular_db_->GetInMemoryFrontier(storage::UpdateUserValueType::kSmallest);
    if (smallest) {
      down_cast<ConsensusFrontier&>(*smallest).MakeExternalSchemaVersionsAtMost(&result);
    }
    return AsString(result);
  };
  auto expected = [](SchemaVersion version) {
    return AsString(CotableSchemaVersionMap{{Uuid::Nil(), version}});
  };
  // YQL keeps the vector indexes updater, which decodes the row, out of the write path.
  auto send = [&](const docdb::LWKeyValueWriteBatchPB& put_batch) {
    return SendWriteBatch(
        put_batch, kWriteHT, kBatchHT, /* vector_indexes= */ nullptr, StorageSet::All(),
        TableType::YQL_TABLE_TYPE);
  };

  docdb::LWKeyValueWriteBatchPB put_batch(&arena_);
  auto* write_pair = put_batch.add_write_pairs();
  write_pair->dup_key(doc_key.Encode().AsSlice());
  write_pair->dup_value(packed_row(3));
  ASSERT_OK(send(put_batch));
  ASSERT_EQ(smallest_schema_versions(), expected(3));

  // External transaction apply.
  put_batch.Clear();
  AddExternalIntentsWritePair(
      &put_batch, txn, kMinSubTransactionId, {{DocPath(doc_key.Encode()), packed_row(2)}},
      involved_tablet);
  ASSERT_OK(send(put_batch));
  put_batch.Clear();
  AddApplyExternalTxn(&put_batch, txn, kWriteHT);
  ASSERT_OK(send(put_batch));
  ASSERT_EQ(smallest_schema_versions(), expected(2));
}

// GH#37821: an op must insert all of its vectors into a vector index at once, so they land in one
// chunk. Otherwise a chunk saved with part of them marks the op as flushed to the index, and
// bootstrap does not replay the op into it. Here one op applies a transaction whose intents are in
// the intents DB and a transaction whose intents come with the op, with a vector in every intents
// record as an xCluster source sends them, and a plain write.
TEST_F(NonTransactionalBatchWriterTest, ApplyInsertsOpVectorsAtOnce) {
  const Uuid involved_tablet = ASSERT_RESULT(Uuid::FromString(kTabletUUID));
  const auto txn1 = ASSERT_RESULT(FullyDecodeTransactionId("0000000000000001"));
  const auto txn2 = ASSERT_RESULT(FullyDecodeTransactionId("0000000000000002"));
  const auto kBatchHT = 5000_usec_ht;
  const auto kWriteHT = 6000_usec_ht;
  constexpr int kRowsPerTxn = 3;

  auto add_txn_rows = [&](
      docdb::LWKeyValueWriteBatchPB* put_batch, const TransactionId& txn, int first_row) {
    for (int row = first_row; row != first_row + kRowsPerTxn; ++row) {
      AddExternalIntentsWritePair(
          put_batch, txn, kMinSubTransactionId,
          {{VectorColumnPath(row), EncodeValue(QLValue::Primitive("vec"))}}, involved_tablet);
    }
  };

  docdb::LWKeyValueWriteBatchPB put_batch(&arena_);
  add_txn_rows(&put_batch, txn1, /* first_row= */ 0);
  ASSERT_OK(SendWriteBatch(put_batch, kWriteHT, kBatchHT));

  put_batch.Clear();
  add_txn_rows(&put_batch, txn2, /* first_row= */ kRowsPerTxn);
  auto* write_pair = put_batch.add_write_pairs();
  write_pair->dup_key(EncodeDocPathKey(VectorColumnPath(2 * kRowsPerTxn)).AsSlice());
  write_pair->dup_value(EncodeValue(QLValue::Primitive("vec")));
  AddApplyExternalTxn(&put_batch, txn1, kWriteHT);
  AddApplyExternalTxn(&put_batch, txn2, kWriteHT);

  auto index = MakeCountingIndex();
  auto indexes = std::make_shared<DocVectorIndexes>();
  indexes->push_back(index);
  ASSERT_OK(SendWriteBatch(
      put_batch, kWriteHT, kBatchHT, indexes, VectorIndexOnlyStorages(),
      TableType::PGSQL_TABLE_TYPE, /* can_advance_intents_flush_op_id= */ nullptr,
      XClusterTargetApplied::kTrue));

  ASSERT_EQ(index->inserted_entries(), 2 * kRowsPerTxn + 1);
  ASSERT_EQ(index->insert_calls(), 1);
}

// GH#34697: an xCluster target writes a row at its source hybrid time, which can be below the
// hybrid time of a vector index that was backfilled before the row arrived, and the index must
// still take the row. The consumer marks its writes with XClusterTargetApplied, except one older
// than that flag, whose ops the external transactions they carry mark instead. Every record of an
// op is gated the same way.
TEST_F(NonTransactionalBatchWriterTest, XClusterWriteBelowIndexHybridTime) {
  const Uuid involved_tablet = ASSERT_RESULT(Uuid::FromString(kTabletUUID));
  const auto txn = ASSERT_RESULT(FullyDecodeTransactionId(kTxnId));
  const auto kBatchHT = 5000_usec_ht;
  const auto kWriteHT = 6000_usec_ht;
  // Above the hybrid time of every write below.
  const auto kIndexHT = 7000_usec_ht;

  auto add_plain_write = [](docdb::LWKeyValueWriteBatchPB* put_batch, int row) {
    auto* write_pair = put_batch->add_write_pairs();
    write_pair->dup_key(EncodeDocPathKey(VectorColumnPath(row)).AsSlice());
    write_pair->dup_value(EncodeValue(QLValue::Primitive("vec")));
  };
  auto inserted_entries = [&](
      const docdb::LWKeyValueWriteBatchPB& put_batch,
      XClusterTargetApplied xcluster_target_applied) -> size_t {
    auto index = MakeCountingIndex(kIndexHT);
    auto indexes = std::make_shared<DocVectorIndexes>();
    indexes->push_back(index);
    CHECK_OK(SendWriteBatch(
        put_batch, kWriteHT, kBatchHT, indexes, VectorIndexOnlyStorages(),
        TableType::PGSQL_TABLE_TYPE, /* can_advance_intents_flush_op_id= */ nullptr,
        xcluster_target_applied));
    return index->inserted_entries();
  };

  docdb::LWKeyValueWriteBatchPB put_batch(&arena_);
  add_plain_write(&put_batch, /* row= */ 0);
  ASSERT_EQ(inserted_entries(put_batch, XClusterTargetApplied::kFalse), 0);
  ASSERT_EQ(inserted_entries(put_batch, XClusterTargetApplied::kTrue), 1);

  // The same op from an older consumer, also applying a transaction.
  put_batch.Clear();
  AddExternalIntentsWritePair(
      &put_batch, txn, kMinSubTransactionId,
      {{VectorColumnPath(1), EncodeValue(QLValue::Primitive("vec"))}}, involved_tablet);
  add_plain_write(&put_batch, /* row= */ 0);
  AddApplyExternalTxn(&put_batch, txn, kWriteHT);
  ASSERT_EQ(inserted_entries(put_batch, XClusterTargetApplied::kFalse), 2);
}

// Applies a transaction that writes the vector column of kNumRows rows.
class ApplyIntentsContextTest : public NonTransactionalBatchWriterTest {
 public:
  struct ApplyResult {
    // Active when the apply stopped at the batch limit.
    ApplyTransactionState state;
    // The rows written to the regular DB.
    std::vector<int> rows;
    // Whether the apply state record was written or deleted.
    bool wrote_apply_state = false;
  };

  void SetUp() override {
    NonTransactionalBatchWriterTest::SetUp();

    docdb::LWKeyValueWriteBatchPB put_batch(&arena_);
    for (int row = 0; row != kNumRows; ++row) {
      auto* write_pair = put_batch.add_write_pairs();
      write_pair->dup_key(EncodeDocPathKey(VectorColumnPath(row)).AsSlice());
      write_pair->dup_value(
          EncodeTableOwnedVectorColumnValue(vector_index::VectorId::GenerateRandom()));
    }
    TransactionalWriter writer(
        put_batch, 5000_usec_ht, txn_id_, IsolationLevel::SNAPSHOT_ISOLATION,
        dockv::PartialRangeKeyIntents::kFalse, /* replicated_batches_state= */ Slice(),
        /* intra_txn_write_id= */ 0, /* applier= */ nullptr);
    rocksdb::WriteBatch write_batch;
    write_batch.SetDirectWriter(&writer);
    ASSERT_OK(intents_db_->Write(write_options(), &write_batch));
  }

  // Runs one batch, without writing it to the regular DB.
  Result<ApplyResult> Apply(
      const ApplyTransactionState* apply_state, const ApplyResumeStates* resume_states,
      const DocVectorIndexesPtr& vector_indexes) {
    const TabletId tablet_id = kTabletUUID;
    const auto commit_ht = 6000_usec_ht;
    const SubtxnSet aborted;
    ConsensusFrontiers frontiers;
    ApplyIntentsContext context(
        tablet_id, txn_id_, apply_state, aborted, commit_ht, /* log_ht= */ commit_ht,
        /* file_filter_ht= */ HybridTime::kMin, OpId(1, 10), &KeyBounds::kNoBounds, *this,
        frontiers, intents_db(), vector_indexes, StorageSet::All(), resume_states,
        TableType::PGSQL_TABLE_TYPE, /* complete_listener= */ {});
    IntentsWriter writer(
        apply_state ? Slice(apply_state->key) : Slice(), HybridTime::kMin, intents_db(), &context);
    ResultCollector collector;
    RETURN_NOT_OK(writer.Apply(collector));
    collector.result.state = context.apply_state();
    return std::move(collector.result);
  }

  static std::shared_ptr<CountingVectorIndex> AddIndex(
      const DocVectorIndexesPtr& indexes, const TableId& table_id) {
    auto index = std::make_shared<CountingVectorIndex>(
        /* table_key_prefix = */ Slice(), ColumnId(11), HybridTime::kMin, table_id);
    indexes->push_back(index);
    return index;
  }

 protected:
  static constexpr int kNumRows = 5;

  const TransactionId txn_id_ = TransactionId::GenerateRandom();

 private:
  class ResultCollector : public rocksdb::DirectWriteHandler {
   public:
    std::pair<Slice, Slice> Put(const SliceParts& key, const SliceParts& value) override {
      KeyBuffer buffer;
      const auto key_slice = key.AsSingleSlice(&buffer);
      if (key_slice.starts_with(dockv::KeyEntryTypeAsChar::kTransactionApplyState)) {
        result.wrote_apply_state = true;
      }
      for (int row = 0; row != kNumRows; ++row) {
        if (key_slice.starts_with(EncodeDocPathKey(VectorColumnPath(row)).AsSlice())) {
          result.rows.push_back(row);
        }
      }
      return {};
    }

    void SingleDelete(const Slice& key) override {}

    ApplyResult result;
  };
};

// Each storage of a resumed apply gets the rows from its own start on.
TEST_F(ApplyIntentsContextTest, StoragesStartAtTheirOwnKeys) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_txn_max_apply_batch_records) = 2;

  // Two batches of the regular DB alone, for the keys an apply stops at.
  const auto first = ASSERT_RESULT(Apply(
      /* apply_state= */ nullptr, /* resume_states= */ nullptr, /* vector_indexes= */ nullptr));
  ASSERT_EQ(first.rows, (std::vector{0, 1}));
  ASSERT_TRUE(first.state.active());
  ASSERT_TRUE(first.wrote_apply_state);
  const auto second = ASSERT_RESULT(Apply(
      &first.state, /* resume_states= */ nullptr, /* vector_indexes= */ nullptr));
  ASSERT_EQ(second.rows, (std::vector{2, 3}));
  ASSERT_TRUE(second.state.active());

  auto indexes = std::make_shared<DocVectorIndexes>();
  auto from_beginning = AddIndex(indexes, "from_beginning");
  auto finished = AddIndex(indexes, "finished");
  auto resumed = AddIndex(indexes, "resumed");

  ApplyResumeStates resume_states {
    .regular = second.state,
    .vector_indexes = {{"from_beginning", {}}, {"resumed", first.state}},
  };
  auto start = resume_states.StartState(txn_id_);
  auto result = ASSERT_RESULT(Apply(&start, &resume_states, indexes));
  EXPECT_FALSE(result.state.active());
  EXPECT_EQ(result.rows, (std::vector{4}));
  EXPECT_TRUE(result.wrote_apply_state);
  EXPECT_EQ(from_beginning->inserted_entries(), kNumRows);
  EXPECT_EQ(finished->inserted_entries(), 0);
  EXPECT_EQ(resumed->inserted_entries(), kNumRows - 2);

  // A regular DB that finished the apply gets nothing, its apply state record included.
  resume_states.regular.reset();
  resume_states.vector_indexes.erase("from_beginning");
  start = resume_states.StartState(txn_id_);
  result = ASSERT_RESULT(Apply(&start, &resume_states, indexes));
  EXPECT_FALSE(result.state.active());
  EXPECT_EQ(result.rows, std::vector<int>());
  EXPECT_FALSE(result.wrote_apply_state);
  EXPECT_EQ(from_beginning->inserted_entries(), kNumRows);
  EXPECT_EQ(finished->inserted_entries(), 0);
  EXPECT_EQ(resumed->inserted_entries(), 2 * (kNumRows - 2));
}

// The apply can stop at the batch limit before a storage starts.
TEST_F(ApplyIntentsContextTest, RegularDBStartsInLaterBatch) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_txn_max_apply_batch_records) = 2;

  const auto first = ASSERT_RESULT(Apply(
      /* apply_state= */ nullptr, /* resume_states= */ nullptr, /* vector_indexes= */ nullptr));
  const auto second = ASSERT_RESULT(Apply(
      &first.state, /* resume_states= */ nullptr, /* vector_indexes= */ nullptr));

  const ApplyResumeStates resume_states {
    .regular = second.state,
    .vector_indexes = {{"from_beginning", {}}},
  };
  const auto start = resume_states.StartState(txn_id_);
  // An apply with vector indexes ignores the batch limit.
  auto result = ASSERT_RESULT(Apply(&start, &resume_states, /* vector_indexes= */ nullptr));
  EXPECT_EQ(result.state, first.state);
  EXPECT_EQ(result.rows, std::vector<int>());
  EXPECT_FALSE(result.wrote_apply_state);

  result = ASSERT_RESULT(Apply(&first.state, &resume_states, /* vector_indexes= */ nullptr));
  EXPECT_EQ(result.state, second.state);
  EXPECT_EQ(result.rows, std::vector<int>());

  result = ASSERT_RESULT(Apply(&second.state, &resume_states, /* vector_indexes= */ nullptr));
  EXPECT_FALSE(result.state.active());
  EXPECT_EQ(result.rows, (std::vector{4}));
  EXPECT_TRUE(result.wrote_apply_state);
}

// As an apply op replayed by bootstrap: only the batches after the first one have resume states.
TEST_F(ApplyIntentsContextTest, ResumeStatesFromSecondBatch) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_txn_max_apply_batch_records) = 2;

  const ApplyResumeStates resume_states {
    .regular = ApplyTransactionState(),
    .vector_indexes = {},
  };
  auto result = ASSERT_RESULT(Apply(
      /* apply_state= */ nullptr, /* resume_states= */ nullptr, /* vector_indexes= */ nullptr));
  auto rows = result.rows;
  while (result.state.active()) {
    const auto state = result.state;
    result = ASSERT_RESULT(Apply(&state, &resume_states, /* vector_indexes= */ nullptr));
    EXPECT_TRUE(result.wrote_apply_state);
    rows.insert(rows.end(), result.rows.begin(), result.rows.end());
  }
  EXPECT_EQ(rows, (std::vector{0, 1, 2, 3, 4}));
}

TEST_F(ApplyIntentsContextTest, StartState) {
  SubtxnSet aborted;
  ASSERT_OK(aborted.SetRange(2, 3));
  const ApplyTransactionState beginning { .key = {}, .write_id = 0, .aborted = aborted };
  const ApplyTransactionState early { .key = "key1", .write_id = 10, .aborted = aborted };
  const ApplyTransactionState late { .key = "key2", .write_id = 20, .aborted = aborted };
  const ApplyTransactionState transaction_start {
    .key = TransactionApplyStartKey(txn_id_), .write_id = 0, .aborted = aborted };

  auto start_state = [this](const ApplyResumeStates& states) {
    return states.StartState(txn_id_);
  };
  EXPECT_FALSE(start_state({}).active());
  EXPECT_EQ(start_state({ .regular = late, .vector_indexes = {} }), late);
  EXPECT_EQ(start_state({ .regular = late, .vector_indexes = {{"index", early}} }), early);
  EXPECT_EQ(start_state({ .regular = early, .vector_indexes = {{"index", late}} }), early);
  EXPECT_EQ(
      start_state({ .regular = {}, .vector_indexes = {{"index1", late}, {"index2", early}} }),
      early);
  EXPECT_EQ(
      start_state({ .regular = late, .vector_indexes = {{"index", beginning}} }),
      transaction_start);
  EXPECT_EQ(
      start_state({ .regular = beginning, .vector_indexes = {{"index", late}} }),
      transaction_start);
}

}  // namespace yb::docdb
