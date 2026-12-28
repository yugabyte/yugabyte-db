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

#include <variant>

#include "yb/common/pgsql_protocol.messages.h"
#include "yb/common/schema.h"

#include "yb/docdb/doc_read_context.h"
#include "yb/docdb/docdb-test.h"
#include "yb/docdb/docdb_test_base.h"
#include "yb/docdb/pgsql_operation.h"

#include "yb/dockv/packed_row.h"

#include "yb/gutil/strings/split.h"

#include "yb/util/flags.h"

DECLARE_bool(ysql_enable_cdr_metadata);
DECLARE_bool(ysql_enable_pack_full_row_update);
DECLARE_bool(ysql_enable_packed_row);
DECLARE_uint64(ysql_packed_row_size_limit);

namespace yb::docdb {

// The PostgreSQL write paths are where the stamp is actually applied - RowPackContext::Complete,
// the liveness writes in ApplyInsert, the new one in ApplyUpdate, and the tombstone in
// ApplyDelete. They are reachable without a running pggate: build the request, apply the operation
// onto a DocWriteBatch, and read the rows back out of RocksDB.
class PgsqlCdrStampingTest : public DocDBTestBase {
 public:
  Schema CreateSchema() override {
    SchemaBuilder builder;
    CHECK_OK(builder.AddHashKeyColumn("k", DataType::INT32));
    CHECK_OK(builder.AddColumn(ColumnSchema(
        "v1", DataType::INT32, ColumnKind::VALUE, Nullable::kTrue, false, false, /* order= */ 2)));
    CHECK_OK(builder.AddColumn(ColumnSchema(
        "v2", DataType::INT32, ColumnKind::VALUE, Nullable::kTrue, false, false, /* order= */ 3)));
    return builder.Build();
  }

 protected:
  // Column ids are assigned from kFirstColumnIdRep, which ASAN and TSAN builds start at 10, with
  // the hash key column first.
  static constexpr ColumnIdRep kV1Id = kFirstColumnIdRep + 1;
  static constexpr ColumnIdRep kV2Id = kFirstColumnIdRep + 2;
  static constexpr uint32_t kOrigin = 42;
  // The only version DocReadContext::TEST_Create registers a packing for.
  static constexpr SchemaVersion kSchemaVersion = 0;

  HybridTime SourceWriteHt() const { return HybridTime::FromMicros(2500); }

  // A copy of what the write reported about the row it found, taken before the arena the response
  // lives in goes away.
  struct WriteOutcome {
    PgsqlResponsePB::RequestStatus status = PgsqlResponsePB::PGSQL_STATUS_OK;
    bool reported = false;
    PgsqlConflictFactsPB::RowState row_state = PgsqlConflictFactsPB::ROW_STATE_UNKNOWN;
    std::optional<uint32_t> existing_origin;
    std::optional<HybridTime> existing_source_write_ht;
    std::optional<HybridTime> existing_write_ht;
    std::optional<std::string> existing_index_base_ybctid;
  };

  // An index tablet reports conflict facts differently, so the fixture has to be able to present
  // itself as one.
  virtual Index IsIndex() const { return Index::kFalse; }

  // A column value to write. Binary covers ybidxbasectid, which is the only non-integer column
  // any of these tests need.
  using ColumnValue = std::pair<ColumnIdRep, std::variant<int32_t, std::string>>;

  // What PostgreSQL asks DocDB to do about a conflict. REPORT is the default here because it is
  // what every test written before refusal existed expects: facts on the response, write applied.
  virtual PgsqlWriteRequestPB::CdrCheck ConflictCheck() const {
    return PgsqlWriteRequestPB::CDR_CHECK_REPORT;
  }

  // Applies one PostgreSQL write. `origin` unset means a local write - the batch carries no stamp,
  // exactly as it would when the apply is not a replication apply.
  Status Write(
      PgsqlWriteRequestPB::PgsqlStmtType stmt_type, int32_t key,
      const std::vector<ColumnValue>& columns,
      std::optional<uint32_t> origin, HybridTime write_ht, WriteOutcome* facts = nullptr) {
    auto arena = SharedThreadSafeArena();
    auto& request = *arena->NewArenaObject<LWPgsqlWriteRequestPB>();
    auto& response = *arena->NewArenaObject<LWPgsqlResponsePB>();

    request.set_stmt_type(stmt_type);
    request.set_client(YQL_CLIENT_PGSQL);
    request.set_cdr_check(ConflictCheck());
    request.add_partition_column_values()->mutable_value()->set_int32_value(key);

    const auto is_update = stmt_type == PgsqlWriteRequestPB::PGSQL_UPDATE;
    for (const auto& [id, value] : columns) {
      auto* column_value =
          is_update ? request.add_column_new_values() : request.add_column_values();
      column_value->set_column_id(id);
      auto* target = column_value->mutable_expr()->mutable_value();
      if (std::holds_alternative<int32_t>(value)) {
        target->set_int32_value(std::get<int32_t>(value));
      } else {
        target->dup_binary_value(std::get<std::string>(value));
      }
    }

    PgsqlWriteOperation op(
        request, std::make_shared<DocReadContext>(DocReadContext::TEST_Create(
            doc_read_context().schema(), IsIndex())),
        kNonTransactionalOperationContext, nullptr /* sidecars */);
    RETURN_NOT_OK(op.Init(&response));

    auto doc_write_batch = MakeDocWriteBatch();
    if (origin) {
      doc_write_batch.SetCdrMetadata(
          {.source_origin = *origin, .source_write_ht = SourceWriteHt()});
    }
    ReadRestartData read_restart_data;
    RETURN_NOT_OK(op.Apply({
      .doc_write_batch = &doc_write_batch,
      .read_operation_data = ReadOperationData(),
      .read_restart_data = &read_restart_data,
      .schema_packing_provider = this,
    }));

    if (facts) {
      facts->status = response.status();
      facts->reported = response.has_conflict_facts();
      if (facts->reported) {
        const auto& reported = response.conflict_facts();
        facts->row_state = reported.row_state();
        if (reported.has_existing_origin()) {
          facts->existing_origin = reported.existing_origin();
        }
        if (reported.has_existing_source_write_ht()) {
          facts->existing_source_write_ht =
              HybridTime(reported.existing_source_write_ht());
        }
        if (reported.has_existing_write_ht()) {
          facts->existing_write_ht = HybridTime(reported.existing_write_ht());
        }
        if (reported.has_existing_index_base_ybctid()) {
          facts->existing_index_base_ybctid = reported.existing_index_base_ybctid().ToBuffer();
        }
      }
    }

    return WriteToRocksDB(doc_write_batch, write_ht);
  }

  // Packs a row the way pggate does for a batched INSERT, with no control fields of its own.
  Result<std::string> PackRow(const std::vector<std::pair<ColumnIdRep, int32_t>>& columns) {
    dockv::RowPackerV1 packer(
        kSchemaVersion,
        VERIFY_RESULT_REF(doc_read_context().schema_packing_storage.GetPacking(kSchemaVersion)),
        std::numeric_limits<ssize_t>::max(), Slice());
    for (const auto& [id, value] : columns) {
      QLValuePB pb;
      pb.set_int32_value(value);
      SCHECK(VERIFY_RESULT(packer.AddValue(ColumnId(id), pb)), InternalError, "Failed to pack");
    }
    // Copied out: the Slice points into the packer's buffer, which dies with it.
    return VERIFY_RESULT(packer.Complete()).ToBuffer();
  }

  // The pggate pass-through: the packed row arrives whole in packed_rows, keyed by its own encoded
  // doc key. Init uses the table root key as the doc key when packed_rows is set, so the request
  // carries the whole key here, which for this schema is the entire prefix.
  Status WritePackedRow(
      int32_t key, const std::string& packed_value, std::optional<uint32_t> origin,
      HybridTime write_ht) {
    auto arena = SharedThreadSafeArena();
    auto& request = *arena->NewArenaObject<LWPgsqlWriteRequestPB>();
    auto& response = *arena->NewArenaObject<LWPgsqlResponsePB>();

    request.set_stmt_type(PgsqlWriteRequestPB::PGSQL_UPSERT);
    request.set_client(YQL_CLIENT_PGSQL);

    const auto& schema = doc_read_context().schema();
    dockv::DocKey doc_key(schema, 0 /* hash */, {dockv::KeyEntryValue::Int32(key)});
    request.add_dup_packed_rows(doc_key.Encode().AsSlice());
    request.add_dup_packed_rows(Slice(packed_value));

    PgsqlWriteOperation op(
        request, std::make_shared<DocReadContext>(DocReadContext::TEST_Create(schema)),
        kNonTransactionalOperationContext, nullptr /* sidecars */);
    RETURN_NOT_OK(op.Init(&response));

    auto doc_write_batch = MakeDocWriteBatch();
    if (origin) {
      doc_write_batch.SetCdrMetadata(
          {.source_origin = *origin, .source_write_ht = SourceWriteHt()});
    }
    ReadRestartData read_restart_data;
    RETURN_NOT_OK(op.Apply({
      .doc_write_batch = &doc_write_batch,
      .read_operation_data = ReadOperationData(),
      .read_restart_data = &read_restart_data,
      .schema_packing_provider = this,
    }));
    return WriteToRocksDB(doc_write_batch, write_ht);
  }

  // Seeds a row so the writes under test have something to find.
  Status Seed(std::optional<uint32_t> origin, HybridTime write_ht, int32_t key = 1) {
    return Write(
        PgsqlWriteRequestPB::PGSQL_INSERT, key, {{kV1Id, 10}, {kV2Id, 20}}, origin, write_ht);
  }
};

// A packed INSERT applied from a remote origin: the stamp goes on the packed row itself, which is
// the row-level entry in this shape.
TEST_F(PgsqlCdrStampingTest, PackedInsertStampsThePackedRow) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_cdr_metadata) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;

  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_INSERT, 1, {{kV1Id, 10}, {kV2Id, 20}}, kOrigin,
      3000_usec_ht));

  auto dump = DocDBDebugDumpToStr();
  ASSERT_STR_CONTAINS(dump, "source origin: 42");
  ASSERT_STR_CONTAINS(dump, "source write ht: { physical: 2500 }");
  // A packed insert has no separate liveness entry.
  ASSERT_STR_NOT_CONTAINS(dump, "SystemColumnId(0)");
}

// pggate packs a row itself for a batched INSERT and sends it whole. That path writes the value
// through unchanged, so the stamp is spliced onto the front there - and the spliced bytes count
// against the packed size limit like any other. Deciding on the size pggate sent stores rows over
// the limit, which is the one thing the limit exists to prevent.
TEST_F(PgsqlCdrStampingTest, PassedThroughPackedRowCountsTheStampAgainstTheSizeLimit) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_cdr_metadata) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;

  auto packed_value = ASSERT_RESULT(PackRow({{kV1Id, 10}, {kV2Id, 20}}));
  // Wide enough for the row pggate sent, too narrow once the stamp is on the front.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_packed_row_size_limit) = packed_value.size() + 1;

  ASSERT_OK(WritePackedRow(1, packed_value, kOrigin, 3000_usec_ht));

  auto dump = DocDBDebugDumpToStr();
  SCOPED_TRACE(dump);
  ASSERT_STR_CONTAINS(dump, "source origin: 42");
  // Over the limit, so it must have gone through the unpack-repack path instead, where the packer
  // spills whatever no longer fits into its own entry. The stamp costs eleven bytes, which is one
  // int32 column's worth here.
  ASSERT_STR_CONTAINS(dump, Format("ColumnId($0); HT", kV2Id));
}

// The same row without a stamp still fits, so it is passed straight through as one packed entry.
// Without this the test above would pass for the wrong reason - a limit too small for the row at
// all, rather than too small once stamped.
TEST_F(PgsqlCdrStampingTest, PassedThroughPackedRowFitsWhenUnstamped) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_cdr_metadata) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;

  auto packed_value = ASSERT_RESULT(PackRow({{kV1Id, 10}, {kV2Id, 20}}));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_packed_row_size_limit) = packed_value.size() + 1;

  ASSERT_OK(WritePackedRow(1, packed_value, std::nullopt, 3000_usec_ht));

  auto dump = DocDBDebugDumpToStr();
  SCOPED_TRACE(dump);
  ASSERT_STR_NOT_CONTAINS(dump, "source origin");
  ASSERT_STR_NOT_CONTAINS(dump, Format("ColumnId($0); HT", kV2Id));
}

// The same insert with packing off: the stamp goes on the liveness column instead, and the column
// entries stay unstamped because the pair describes the row, not any one column.
TEST_F(PgsqlCdrStampingTest, NonPackedInsertStampsTheLivenessColumn) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_cdr_metadata) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = false;

  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_INSERT, 1, {{kV1Id, 10}, {kV2Id, 20}}, kOrigin,
      3000_usec_ht));

  auto dump = DocDBDebugDumpToStr();
  ASSERT_STR_CONTAINS(dump, "SystemColumnId(0)");
  // Exactly one entry carries the stamp: the liveness column.
  size_t stamps = 0;
  for (size_t pos = dump.find("source origin: 42"); pos != std::string::npos;
       pos = dump.find("source origin: 42", pos + 1)) {
    ++stamps;
  }
  ASSERT_EQ(stamps, 1) << "the stamp must be row-level, not per-column; dump:\n" << dump;
}

// A partial UPDATE writes only the changed column, so the liveness column is written to be the
// row-level entry that carries the stamp.
TEST_F(PgsqlCdrStampingTest, PartialUpdateStampsALivenessEntry) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_cdr_metadata) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;

  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_INSERT, 1, {{kV1Id, 10}, {kV2Id, 20}}, std::nullopt,
      3000_usec_ht));
  // Only one of the two non-key columns, so this takes the partial path rather than repacking.
  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_UPDATE, 1, {{kV1Id, 11}}, kOrigin, 4000_usec_ht));

  auto dump = DocDBDebugDumpToStr();
  ASSERT_STR_CONTAINS(dump, "SystemColumnId(0); HT{ physical: 4000 }");
  ASSERT_STR_CONTAINS(dump, "source origin: 42");
}

// The same partial UPDATE applied locally still writes the row-level entry, unstamped. That is
// what lets the reader tell a local write from a stale remote one underneath it.
TEST_F(PgsqlCdrStampingTest, LocalPartialUpdateWritesAnUnstampedLivenessEntry) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_cdr_metadata) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;

  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_INSERT, 1, {{kV1Id, 10}, {kV2Id, 20}}, std::nullopt,
      3000_usec_ht));
  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_UPDATE, 1, {{kV1Id, 11}}, std::nullopt, 4000_usec_ht));

  auto dump = DocDBDebugDumpToStr();
  ASSERT_STR_CONTAINS(dump, "SystemColumnId(0); HT{ physical: 4000 }");
  ASSERT_STR_NOT_CONTAINS(dump, "source origin");
}

// An UPDATE can arrive with no column values at all: ybOptimizeModifyTable strips unmodified
// primary key columns, so `SET pk = <the value it already has>` reaches DocDB empty and reports
// skipped. It must write no row-level entry either - the entry means "this statement produced
// this row version", and here nothing was produced. Writing one would move the row's last-writer
// time and, as below, silently discard a remote origin's claim on the current version.
TEST_F(PgsqlCdrStampingTest, UpdateWithNoColumnsWritesNoRowLevelEntry) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_cdr_metadata) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;

  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_INSERT, 1, {{kV1Id, 10}, {kV2Id, 20}}, kOrigin, 3000_usec_ht));
  ASSERT_OK(Write(PgsqlWriteRequestPB::PGSQL_UPDATE, 1, {}, std::nullopt, 4000_usec_ht));

  auto dump = DocDBDebugDumpToStr();
  ASSERT_STR_NOT_CONTAINS(dump, "SystemColumnId(0); HT{ physical: 4000 }");
  // The remote insert is still the newest row-level entry, so the row still reads as remote.
  ASSERT_STR_CONTAINS(dump, "source origin: 42");
}

// With the feature off a local partial UPDATE writes exactly what it always wrote - no row-level
// entry at all. This is the cost boundary: clusters without CDR pay nothing.
TEST_F(PgsqlCdrStampingTest, LocalPartialUpdateWritesNothingExtraWithFeatureOff) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_cdr_metadata) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;

  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_INSERT, 1, {{kV1Id, 10}, {kV2Id, 20}}, std::nullopt,
      3000_usec_ht));
  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_UPDATE, 1, {{kV1Id, 11}}, std::nullopt, 4000_usec_ht));

  auto dump = DocDBDebugDumpToStr();
  // No row-level entry should be written when the feature is off.
  ASSERT_STR_NOT_CONTAINS(dump, "SystemColumnId(0); HT{ physical: 4000 }");
}

// A remote DELETE stamps the tombstone. This is the case a column-based scheme could not express,
// and what delete_origin_differs reads.
TEST_F(PgsqlCdrStampingTest, DeleteStampsTheTombstone) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_cdr_metadata) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;

  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_INSERT, 1, {{kV1Id, 10}, {kV2Id, 20}}, std::nullopt,
      3000_usec_ht));
  ASSERT_OK(Write(PgsqlWriteRequestPB::PGSQL_DELETE, 1, {}, kOrigin, 4000_usec_ht));

  auto dump = DocDBDebugDumpToStr();
  ASSERT_STR_CONTAINS(dump, "DEL; cdr source origin: 42");
}


// The read-before-write already knows who last wrote the row it is about to overwrite. These cover
// reporting that to PostgreSQL, which is what classifies the conflict - a tablet sees only its own
// table, never the base table and its unique indexes together.
class PgsqlConflictFactsTest : public PgsqlCdrStampingTest {
 protected:
  void SetUp() override {
    PgsqlCdrStampingTest::SetUp();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_cdr_metadata) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  }

  google::FlagSaver flag_saver_;
};

// A remote UPDATE over a locally written row. No origin comes back, and that absence is the
// answer: the row was written locally. Its DocDB write time is the only thing a last-writer-wins
// resolver can order such a row by, so it has to be reported too.
TEST_F(PgsqlConflictFactsTest, PresentLocalRow) {
  ASSERT_OK(Seed(std::nullopt, 3000_usec_ht));

  WriteOutcome outcome;
  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_UPDATE, 1, {{kV1Id, 11}}, kOrigin, 4000_usec_ht, &outcome));

  ASSERT_TRUE(outcome.reported);
  ASSERT_EQ(outcome.row_state, PgsqlConflictFactsPB::ROW_STATE_PRESENT);
  ASSERT_FALSE(outcome.existing_origin.has_value())
      << "a locally written row must report no origin, not origin 0";
  ASSERT_FALSE(outcome.existing_source_write_ht.has_value());
  ASSERT_EQ(outcome.existing_write_ht, 3000_usec_ht);
}

// The same update over a row a replication apply wrote. Both halves of the stamp come back.
TEST_F(PgsqlConflictFactsTest, PresentRemoteRow) {
  ASSERT_OK(Seed(kOrigin, 3000_usec_ht));

  WriteOutcome outcome;
  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_UPDATE, 1, {{kV1Id, 11}}, kOrigin, 4000_usec_ht, &outcome));

  ASSERT_TRUE(outcome.reported);
  ASSERT_EQ(outcome.row_state, PgsqlConflictFactsPB::ROW_STATE_PRESENT);
  ASSERT_EQ(outcome.existing_origin, kOrigin);
  ASSERT_EQ(outcome.existing_source_write_ht, SourceWriteHt());
  ASSERT_EQ(outcome.existing_write_ht, 3000_usec_ht);
}

// Nothing at the key. The existing-row fields stay unset rather than reporting zeroes, so a caller
// cannot mistake "no row" for "a row written by origin 0 at time 0".
TEST_F(PgsqlConflictFactsTest, MissingRow) {
  WriteOutcome outcome;
  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_UPDATE, 1, {{kV1Id, 11}}, kOrigin, 4000_usec_ht, &outcome));

  ASSERT_TRUE(outcome.reported);
  ASSERT_EQ(outcome.row_state, PgsqlConflictFactsPB::ROW_STATE_MISSING);
  ASSERT_FALSE(outcome.existing_origin.has_value());
  ASSERT_FALSE(outcome.existing_source_write_ht.has_value());
}

// A deleted row reports MISSING, not a state of its own. A local delete leaves an unstamped
// tombstone that reads exactly like a key that never existed, so the two cannot be told apart from
// here - see the TODO on PgsqlConflictFactsPB::RowState. Both deletes are covered so that adding
// ROW_STATE_DELETED later has to change this test deliberately.
TEST_F(PgsqlConflictFactsTest, DeletedRowReportsMissing) {
  // A separate row per case, so neither can see the other's tombstone.
  constexpr int32_t kLocallyDeleted = 1;
  constexpr int32_t kRemotelyDeleted = 2;

  ASSERT_OK(Seed(std::nullopt, 3000_usec_ht, kLocallyDeleted));
  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_DELETE, kLocallyDeleted, {}, std::nullopt, 4000_usec_ht));
  ASSERT_OK(Seed(std::nullopt, 3000_usec_ht, kRemotelyDeleted));
  ASSERT_OK(Write(PgsqlWriteRequestPB::PGSQL_DELETE, kRemotelyDeleted, {}, kOrigin, 4000_usec_ht));

  for (const auto key : {kLocallyDeleted, kRemotelyDeleted}) {
    SCOPED_TRACE(Format("key: $0", key));
    WriteOutcome outcome;
    ASSERT_OK(Write(
        PgsqlWriteRequestPB::PGSQL_UPDATE, key, {{kV1Id, 11}}, kOrigin, 5000_usec_ht, &outcome));

    ASSERT_TRUE(outcome.reported);
    ASSERT_EQ(outcome.row_state, PgsqlConflictFactsPB::ROW_STATE_MISSING);
    ASSERT_FALSE(outcome.existing_origin.has_value());
  }
}

// An INSERT that collides. The duplicate-key status is set exactly as before - the facts are
// additive, so anything already classifying this response keeps working.
TEST_F(PgsqlConflictFactsTest, InsertOntoAnExistingRow) {
  ASSERT_OK(Seed(std::nullopt, 3000_usec_ht));

  WriteOutcome outcome;
  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_INSERT, 1, {{kV1Id, 11}, {kV2Id, 21}}, kOrigin, 4000_usec_ht,
      &outcome));

  ASSERT_EQ(outcome.status, PgsqlResponsePB::PGSQL_STATUS_DUPLICATE_KEY_ERROR);
  ASSERT_TRUE(outcome.reported);
  ASSERT_EQ(outcome.row_state, PgsqlConflictFactsPB::ROW_STATE_PRESENT);
}

// A remote DELETE reports the row it is about to remove, which is what delete_origin_differs needs.
TEST_F(PgsqlConflictFactsTest, DeleteReportsTheRowItRemoves) {
  ASSERT_OK(Seed(kOrigin, 3000_usec_ht));

  WriteOutcome outcome;
  ASSERT_OK(Write(PgsqlWriteRequestPB::PGSQL_DELETE, 1, {}, kOrigin, 4000_usec_ht, &outcome));

  ASSERT_TRUE(outcome.reported);
  ASSERT_EQ(outcome.row_state, PgsqlConflictFactsPB::ROW_STATE_PRESENT);
  ASSERT_EQ(outcome.existing_origin, kOrigin);
}

// A local write reports nothing at all. Conflict detection is for replication applies, and the
// response field must not appear on ordinary traffic.
TEST_F(PgsqlConflictFactsTest, LocalWriteReportsNothing) {
  ASSERT_OK(Seed(std::nullopt, 3000_usec_ht));

  WriteOutcome outcome;
  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_UPDATE, 1, {{kV1Id, 11}}, std::nullopt, 4000_usec_ht, &outcome));

  ASSERT_FALSE(outcome.reported);
}

// Nor does a remote apply while the feature is off, since the batch then carries no CDR metadata
// for the same reason it writes no stamp.
TEST_F(PgsqlConflictFactsTest, NothingReportedWithFeatureOff) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_cdr_metadata) = false;
  ASSERT_OK(Seed(std::nullopt, 3000_usec_ht));

  WriteOutcome outcome;
  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_UPDATE, 1, {{kV1Id, 11}}, kOrigin, 4000_usec_ht, &outcome));

  ASSERT_FALSE(outcome.reported);
}

// The row-level entry the facts come from can be either shape, and a partial update produces the
// other one. Packing off puts the stamp on a liveness column instead of a packed row; the reported
// facts must not depend on which.
TEST_F(PgsqlConflictFactsTest, PresentRemoteRowWithoutPacking) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = false;
  ASSERT_OK(Seed(kOrigin, 3000_usec_ht));

  WriteOutcome outcome;
  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_UPDATE, 1, {{kV1Id, 11}}, kOrigin, 4000_usec_ht, &outcome));

  ASSERT_TRUE(outcome.reported);
  ASSERT_EQ(outcome.row_state, PgsqlConflictFactsPB::ROW_STATE_PRESENT);
  ASSERT_EQ(outcome.existing_origin, kOrigin);
  ASSERT_EQ(outcome.existing_source_write_ht, SourceWriteHt());
  ASSERT_EQ(outcome.existing_write_ht, 3000_usec_ht);
}

// A local write on top of a remote one hides the older stamp, and the facts have to follow the
// newest row-level entry rather than the oldest.
TEST_F(PgsqlConflictFactsTest, LocalWriteSupersedesAnOlderStamp) {
  ASSERT_OK(Seed(kOrigin, 3000_usec_ht));
  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_UPDATE, 1, {{kV1Id, 11}}, std::nullopt, 4000_usec_ht));

  WriteOutcome outcome;
  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_UPDATE, 1, {{kV2Id, 21}}, kOrigin, 5000_usec_ht, &outcome));

  ASSERT_TRUE(outcome.reported);
  ASSERT_EQ(outcome.row_state, PgsqlConflictFactsPB::ROW_STATE_PRESENT);
  ASSERT_FALSE(outcome.existing_origin.has_value())
      << "the newest row-level entry is the local update, so the row reads as locally written";
  ASSERT_EQ(outcome.existing_write_ht, 4000_usec_ht);
}

// Log mode: the conflict is reported and the write happens anyway. Asserted separately from
// the reporting above because "we told PostgreSQL" and "we still applied it" are different
// promises, and refusal breaks the second one without touching the first.
TEST_F(PgsqlConflictFactsTest, ReportingDoesNotHoldTheWriteBack) {
  ASSERT_OK(Seed(std::nullopt, 3000_usec_ht));

  WriteOutcome outcome;
  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_UPDATE, 1, {{kV1Id, 11}}, kOrigin, 4000_usec_ht, &outcome));

  ASSERT_TRUE(outcome.reported);
  ASSERT_EQ(outcome.status, PgsqlResponsePB::PGSQL_STATUS_OK);
  ASSERT_STR_CONTAINS(DocDBDebugDumpToStr(), "HT{ physical: 4000 }");
}

// The same read, with PostgreSQL asking for the write to be refused instead of reported. This is
// error mode, and it is the duplicate key mechanism reused: the row is not written and the failure
// rides out on the operation's status, where nothing downstream can quietly drop it.
class PgsqlConflictRefusalTest : public PgsqlConflictFactsTest {
 protected:
  PgsqlWriteRequestPB::CdrCheck ConflictCheck() const override {
    return PgsqlWriteRequestPB::CDR_CHECK_REFUSE;
  }
};

// A remote UPDATE over a row the local side wrote. The local write stamped nothing, and an absent
// origin differs from any origin being replayed, so this would overwrite a change the apply has
// never seen.
TEST_F(PgsqlConflictRefusalTest, RefusesAnUpdateOverALocallyWrittenRow) {
  ASSERT_OK(Seed(std::nullopt, 3000_usec_ht));

  WriteOutcome outcome;
  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_UPDATE, 1, {{kV1Id, 11}}, kOrigin, 4000_usec_ht, &outcome));

  ASSERT_EQ(outcome.status, PgsqlResponsePB::PGSQL_STATUS_CDR_REFUSED);
  // The facts still travel, because they are the explanation PostgreSQL classifies from.
  ASSERT_TRUE(outcome.reported);
  ASSERT_EQ(outcome.row_state, PgsqlConflictFactsPB::ROW_STATE_PRESENT);
  // The point of refusing. Status alone would be satisfied by a write that landed anyway.
  ASSERT_STR_NOT_CONTAINS(DocDBDebugDumpToStr(), "HT{ physical: 4000 }");
}

// A third party's row, rather than a local one. Same answer for a different reason - the origins
// differ - which is what makes the unset-origin case above a comparison and not a special case.
TEST_F(PgsqlConflictRefusalTest, RefusesAnUpdateOverAnotherOriginsRow) {
  ASSERT_OK(Seed(kOrigin + 1, 3000_usec_ht));

  WriteOutcome outcome;
  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_UPDATE, 1, {{kV1Id, 11}}, kOrigin, 4000_usec_ht, &outcome));

  ASSERT_EQ(outcome.status, PgsqlResponsePB::PGSQL_STATUS_CDR_REFUSED);
  ASSERT_STR_NOT_CONTAINS(DocDBDebugDumpToStr(), "HT{ physical: 4000 }");
}

// An apply overwriting its own earlier apply is the ordinary case, not a conflict. Without this
// the feature would refuse every second row of a normal replication stream.
TEST_F(PgsqlConflictRefusalTest, AppliesAnUpdateOverItsOwnOriginsRow) {
  ASSERT_OK(Seed(kOrigin, 3000_usec_ht));

  WriteOutcome outcome;
  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_UPDATE, 1, {{kV1Id, 11}}, kOrigin, 4000_usec_ht, &outcome));

  ASSERT_EQ(outcome.status, PgsqlResponsePB::PGSQL_STATUS_OK);
  ASSERT_STR_CONTAINS(DocDBDebugDumpToStr(), "HT{ physical: 4000 }");
}

// update_missing is a conflict, but the write it would refuse does nothing in the first place.
// Failing here would cost a round trip to reach the same state, so it is reported and not refused.
TEST_F(PgsqlConflictRefusalTest, DoesNotRefuseAMissingRow) {
  WriteOutcome outcome;
  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_UPDATE, 1, {{kV1Id, 11}}, kOrigin, 4000_usec_ht, &outcome));

  ASSERT_EQ(outcome.status, PgsqlResponsePB::PGSQL_STATUS_OK);
  ASSERT_TRUE(outcome.reported);
  ASSERT_EQ(outcome.row_state, PgsqlConflictFactsPB::ROW_STATE_MISSING);
}

// DELETE takes its own path to the same read, so it needs its own case - the tombstone must not be
// written either.
TEST_F(PgsqlConflictRefusalTest, RefusesADeleteOverALocallyWrittenRow) {
  ASSERT_OK(Seed(std::nullopt, 3000_usec_ht));

  WriteOutcome outcome;
  ASSERT_OK(Write(PgsqlWriteRequestPB::PGSQL_DELETE, 1, {}, kOrigin, 4000_usec_ht, &outcome));

  ASSERT_EQ(outcome.status, PgsqlResponsePB::PGSQL_STATUS_CDR_REFUSED);
  ASSERT_STR_NOT_CONTAINS(DocDBDebugDumpToStr(), "HT{ physical: 4000 }");
}

// A local write is never a replication apply, so there is no origin to differ from and nothing to
// refuse, whatever the request asked for.
TEST_F(PgsqlConflictRefusalTest, NeverRefusesALocalWrite) {
  ASSERT_OK(Seed(kOrigin, 3000_usec_ht));

  WriteOutcome outcome;
  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_UPDATE, 1, {{kV1Id, 11}}, std::nullopt, 4000_usec_ht, &outcome));

  ASSERT_EQ(outcome.status, PgsqlResponsePB::PGSQL_STATUS_OK);
  ASSERT_STR_CONTAINS(DocDBDebugDumpToStr(), "HT{ physical: 4000 }");
}

// Detection off is the default, and it must cost nothing: no facts, no comparison, and the write
// applied exactly as it would have been before any of this existed.
class PgsqlConflictCheckOffTest : public PgsqlConflictFactsTest {
 protected:
  PgsqlWriteRequestPB::CdrCheck ConflictCheck() const override {
    return PgsqlWriteRequestPB::CDR_CHECK_NONE;
  }
};

TEST_F(PgsqlConflictCheckOffTest, ReportsNothingAndAppliesTheWrite) {
  ASSERT_OK(Seed(std::nullopt, 3000_usec_ht));

  WriteOutcome outcome;
  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_UPDATE, 1, {{kV1Id, 11}}, kOrigin, 4000_usec_ht, &outcome));

  ASSERT_FALSE(outcome.reported);
  ASSERT_EQ(outcome.status, PgsqlResponsePB::PGSQL_STATUS_OK);
  ASSERT_STR_CONTAINS(DocDBDebugDumpToStr(), "HT{ physical: 4000 }");
}

// A unique index tablet. Its rows are keyed by the indexed value and carry the base table row's
// ybctid, so a duplicate key is a conflict whose other side lives in a different tablet entirely.
//
// What an index entry cannot answer is who last wrote the row: PostgreSQL rewrites an index entry
// only when the update touches one of that index's key columns, so after any number of updates to
// other columns the entry still carries the stamp of an older row version. These cover reporting
// the ybctid and withholding the stamp.
class PgsqlIndexConflictFactsTest : public PgsqlConflictFactsTest {
 public:
  Schema CreateSchema() override {
    SchemaBuilder builder;
    CHECK_OK(builder.AddHashKeyColumn("v1", DataType::INT32));
    CHECK_OK(builder.AddColumn(ColumnSchema(
        "ybidxbasectid", DataType::BINARY, ColumnKind::VALUE, Nullable::kFalse, false, false,
        /* order= */ 2)));
    return builder.Build();
  }

 protected:
  Index IsIndex() const override { return Index::kTrue; }

  static constexpr ColumnIdRep kBaseCtidId = kFirstColumnIdRep + 1;

  // A base table ybctid is an encoded DocKey. Nothing here decodes it, so any stable bytes will
  // do - only that they come back unchanged matters.
  static std::string BaseCtid(char tag) { return std::string(8, tag); }

  Status InsertEntry(
      int32_t indexed_value, const std::string& base_ctid, std::optional<uint32_t> origin,
      HybridTime write_ht, WriteOutcome* facts = nullptr) {
    return Write(
        PgsqlWriteRequestPB::PGSQL_INSERT, indexed_value, {{kBaseCtidId, base_ctid}}, origin,
        write_ht, facts);
  }
};

// A remote INSERT that collides with an existing entry. The response names the base row that owns
// the entry, which is the only way PostgreSQL can find the other side of the conflict without a
// second round trip.
TEST_F(PgsqlIndexConflictFactsTest, DuplicateReportsTheBaseRowYbctid) {
  ASSERT_OK(InsertEntry(5, BaseCtid('a'), kOrigin, 3000_usec_ht));

  WriteOutcome outcome;
  ASSERT_OK(InsertEntry(5, BaseCtid('b'), kOrigin, 4000_usec_ht, &outcome));

  ASSERT_EQ(outcome.status, PgsqlResponsePB::PGSQL_STATUS_DUPLICATE_KEY_ERROR);
  ASSERT_TRUE(outcome.reported);
  ASSERT_EQ(outcome.row_state, PgsqlConflictFactsPB::ROW_STATE_PRESENT);
  ASSERT_EQ(outcome.existing_index_base_ybctid, BaseCtid('a'))
      << "the conflict is with the entry already there, not the one being written";
}

// The same collision, with the existing entry written by a replication apply so it does carry a
// stamp. Reporting that stamp is what this withholds: it describes the last write to the indexed
// column, not the last write to the row, so a resolver comparing it would order the wrong pair of
// events. The base row named above holds the facts that can be trusted.
TEST_F(PgsqlIndexConflictFactsTest, DuplicateWithholdsTheIndexEntryStamp) {
  ASSERT_OK(InsertEntry(5, BaseCtid('a'), kOrigin, 3000_usec_ht));

  WriteOutcome outcome;
  ASSERT_OK(InsertEntry(5, BaseCtid('b'), kOrigin, 4000_usec_ht, &outcome));

  ASSERT_TRUE(outcome.reported);
  ASSERT_EQ(outcome.row_state, PgsqlConflictFactsPB::ROW_STATE_PRESENT);
  ASSERT_FALSE(outcome.existing_origin.has_value())
      << "an index entry's stamp can predate the row's newest version, so it must not be reported";
  ASSERT_FALSE(outcome.existing_source_write_ht.has_value());
  ASSERT_FALSE(outcome.existing_write_ht.has_value())
      << "the index entry's own write time is stale for the same reason";
}

// No collision. The absent ybctid is what says there is no other side, matching how the base table
// reports a missing row.
TEST_F(PgsqlIndexConflictFactsTest, NoDuplicateReportsMissing) {
  WriteOutcome outcome;
  ASSERT_OK(InsertEntry(5, BaseCtid('a'), kOrigin, 3000_usec_ht, &outcome));

  ASSERT_EQ(outcome.status, PgsqlResponsePB::PGSQL_STATUS_OK);
  ASSERT_TRUE(outcome.reported);
  ASSERT_EQ(outcome.row_state, PgsqlConflictFactsPB::ROW_STATE_MISSING);
  ASSERT_FALSE(outcome.existing_index_base_ybctid.has_value());
}

// Ordinary index maintenance, not a replication apply. Nothing is reported, so the wider read the
// ybctid needs is confined to the apply path.
TEST_F(PgsqlIndexConflictFactsTest, LocalDuplicateReportsNothing) {
  ASSERT_OK(InsertEntry(5, BaseCtid('a'), std::nullopt, 3000_usec_ht));

  WriteOutcome outcome;
  ASSERT_OK(InsertEntry(5, BaseCtid('b'), std::nullopt, 4000_usec_ht, &outcome));

  ASSERT_EQ(outcome.status, PgsqlResponsePB::PGSQL_STATUS_DUPLICATE_KEY_ERROR);
  ASSERT_FALSE(outcome.reported);
}

// Every ordered pair of second-writer/first-writer operations on one row. The rule under test is
// uniform across all of them: the newest row-level entry describes the row, so it carries a stamp
// exactly when the last write that produced one came from a replication apply. Which columns each
// write touched, and whether they were the same column, must not change that.
YB_DEFINE_ENUM(CdrOp, (kLocalUpdateV1)(kLocalUpdateV2)(kLocalDelete)
                      (kRemoteUpdateV1)(kRemoteUpdateV2)(kRemoteDelete));

bool IsRemote(CdrOp op) {
  return op == CdrOp::kRemoteUpdateV1 || op == CdrOp::kRemoteUpdateV2 ||
         op == CdrOp::kRemoteDelete;
}

bool IsDelete(CdrOp op) {
  return op == CdrOp::kLocalDelete || op == CdrOp::kRemoteDelete;
}

class PgsqlCdrInterleavingTest
    : public PgsqlCdrStampingTest,
      public ::testing::WithParamInterface<std::tuple<CdrOp, CdrOp>> {
 protected:
  void SetUp() override {
    PgsqlCdrStampingTest::SetUp();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_cdr_metadata) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  }

  Status Apply(CdrOp op, HybridTime write_ht) {
    const auto origin = IsRemote(op) ? std::optional<uint32_t>(kOrigin) : std::nullopt;
    switch (op) {
      case CdrOp::kLocalDelete: [[fallthrough]];
      case CdrOp::kRemoteDelete:
        return Write(PgsqlWriteRequestPB::PGSQL_DELETE, 1, {}, origin, write_ht);
      case CdrOp::kLocalUpdateV1: [[fallthrough]];
      case CdrOp::kRemoteUpdateV1:
        return Write(PgsqlWriteRequestPB::PGSQL_UPDATE, 1, {{kV1Id, 11}}, origin, write_ht);
      case CdrOp::kLocalUpdateV2: [[fallthrough]];
      case CdrOp::kRemoteUpdateV2:
        return Write(PgsqlWriteRequestPB::PGSQL_UPDATE, 1, {{kV2Id, 21}}, origin, write_ht);
    }
    return STATUS(InvalidArgument, "unknown op");
  }

  // The row-level entry of our single row with the highest write time. A liveness column, a
  // tombstone and a packed row all describe the row as a whole, so all three qualify.
  //
  // Selected by write time rather than by position: the dump is ordered by key, so the bare
  // DocKey entries sort before the SystemColumnId(0) ones whatever their hybrid times are.
  std::string NewestRowLevelEntry(const std::string& dump) {
    std::string newest;
    int64_t newest_ht = -1;
    for (const auto& line : StringSplit(dump, '\n')) {
      const auto is_liveness = line.find("[SystemColumnId(0); HT{") != std::string::npos;
      const auto is_root = line.find("], []), [HT{") != std::string::npos;
      if (!is_liveness && !is_root) {
        continue;
      }
      static const std::string kMarker = "physical: ";
      const auto pos = line.find(kMarker);
      if (pos == std::string::npos) {
        continue;
      }
      const auto ht = atoll(line.c_str() + pos + kMarker.size());
      if (ht > newest_ht) {
        newest_ht = ht;
        newest = line;
      }
    }
    return newest;
  }
};

INSTANTIATE_TEST_CASE_P(
    AllPairs, PgsqlCdrInterleavingTest,
    ::testing::Combine(::testing::ValuesIn(kCdrOpArray), ::testing::ValuesIn(kCdrOpArray)));

TEST_P(PgsqlCdrInterleavingTest, NewestRowLevelEntryDescribesTheRow) {
  const auto [first, second] = GetParam();
  SCOPED_TRACE(Format("first: $0, second: $1", first, second));

  // Seed locally, so every case starts from an unstamped packed row.
  ASSERT_OK(Write(
      PgsqlWriteRequestPB::PGSQL_INSERT, 1, {{kV1Id, 10}, {kV2Id, 20}}, std::nullopt,
      3000_usec_ht));
  ASSERT_OK(Apply(first, 4000_usec_ht));
  ASSERT_OK(Apply(second, 5000_usec_ht));

  const auto dump = DocDBDebugDumpToStr();
  const auto newest = NewestRowLevelEntry(dump);
  ASSERT_FALSE(newest.empty()) << "no row-level entry at all; dump:\n" << dump;

  // Once the row is gone, nothing the second write does reaches disk: an UPDATE finds no row to
  // update, and a second DELETE finds no row to delete. The newest row-level entry is then still
  // the tombstone from the DELETE that actually removed the row, which is the right answer -
  // delete_origin_differs should name whoever deleted it, not whoever tried to delete it again.
  const auto second_wrote = !IsDelete(first);
  const auto expected_writer = second_wrote ? second : first;
  const auto expected_ht = second_wrote ? "physical: 5000" : "physical: 4000";

  ASSERT_STR_CONTAINS(newest, expected_ht);
  ASSERT_EQ(newest.find("source origin: 42") != std::string::npos, IsRemote(expected_writer))
      << "newest row-level entry: " << newest << "\nfull dump:\n" << dump;
}

}  // namespace yb::docdb
