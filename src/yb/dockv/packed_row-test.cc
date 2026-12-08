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

#include <array>

#include <gtest/gtest.h>

#include "yb/common/ql_value.h"
#include "yb/common/schema.h"

#include "yb/dockv/doc_vector_id.h"
#include "yb/dockv/dockv_test_util.h"
#include "yb/dockv/packed_row.h"
#include "yb/dockv/packed_value.h"
#include "yb/dockv/primitive_value.h"
#include "yb/dockv/schema_packing.h"
#include "yb/dockv/value.h"
#include "yb/dockv/value_packing_v2.h"
#include "yb/dockv/value_type.h"

#include "yb/util/fast_varint.h"
#include "yb/util/random_util.h"
#include "yb/util/status_format.h"
#include "yb/util/test_macros.h"

#include "yb/vector_index/vector_index_fwd.h"

namespace yb::dockv {

template <class Packer, class Decoder>
void TestRowPacking(
    const Schema& schema, const std::vector<QLValuePB>& values) {
  auto value_type = Decoder::kValueEntryType;
  ASSERT_EQ(schema.num_columns() - schema.num_key_columns(), values.size());
  constexpr int kVersion = 1;
  SchemaPacking schema_packing(TableType::PGSQL_TABLE_TYPE, schema);
  Packer packer(
      kVersion, schema_packing, /* packed_size_limit= */ std::numeric_limits<int64_t>::max(),
      /* value_control_fields= */ Slice());
  size_t idx = schema.num_key_columns();
  for (const auto& value : values) {
    auto column_id = schema.column_id(idx);
    ASSERT_OK(packer.AddValue(column_id, value));
    ++idx;
  }
  auto packed = ASSERT_RESULT(packer.Complete());
  ASSERT_EQ(static_cast<ValueEntryType>(packed.consume_byte()), value_type);
  auto version = ASSERT_RESULT(FastDecodeUnsignedVarInt(&packed));
  ASSERT_EQ(version, kVersion);
  Decoder decoder(schema_packing, packed.data());
  ValueBuffer buffer;
  for (size_t i = schema.num_key_columns(); i != schema.num_columns(); ++i) {
    auto value_column_index = i - schema.num_key_columns();
    auto value_slice = decoder.FetchValue(value_column_index);
    const auto& value = values[value_column_index];
    ASSERT_EQ(IsNull(value), value_slice.IsNull());
    if (IsNull(value)) {
      VLOG(1) << i << ": <NULL>";
      continue;
    }
    buffer.Clear();
    switch (value_type) {
      case ValueEntryType::kPackedRowV1:
        AppendEncodedValue(value, &buffer);
        break;
      case ValueEntryType::kPackedRowV2:
        PackQLValueV2(value, schema.column(i).type_info()->type, &buffer);
        break;
      default:
        FAIL();
    }
    ASSERT_EQ(buffer.AsSlice().ToDebugHexString(), value_slice->ToDebugHexString());
    auto decoded_value = ASSERT_RESULT(UnpackPrimitiveValue(
        value_slice, schema.column(i).type_info()->type));
    auto expected = PrimitiveValue::FromQLValuePB(value);
    ASSERT_EQ(decoded_value, expected);
    VLOG(1) << i << ": " << value_slice->ToDebugHexString() << ", " << decoded_value;
  }
}

Result<Schema> BuildSchema(const std::vector<DataType>& types, bool allow_nullable = true) {
  SchemaBuilder builder;
  RETURN_NOT_OK(builder.AddHashKeyColumn("h1", DataType::INT32));
  RETURN_NOT_OK(builder.AddKeyColumn("r1", DataType::STRING));
  for (DataType type : types) {
    auto name = "v_" + std::to_string(builder.next_column_id());
    if (!allow_nullable || RandomUniformBool()) {
      RETURN_NOT_OK(builder.AddColumn(name, type));
    } else {
      RETURN_NOT_OK(builder.AddNullableColumn(name, type));
    }
  }
  return builder.Build();
}

template <class Packer, class Decoder>
void TestPacking(const std::vector<DataType>& types) {
  constexpr auto kNumIterations = 1000;

  auto schema = ASSERT_RESULT(BuildSchema(types));
  std::vector<QLValuePB> values;
  values.reserve(types.size());
  for (int i = 0; i != kNumIterations; ++i) {
    values.clear();
    size_t idx = schema.num_key_columns();
    for (DataType type : types) {
      // Generate slightly less than one null per row on average.
      if (schema.column(idx).is_nullable() && RandomUniformInt<size_t>(0, types.size()) == 0) {
        values.emplace_back();
      } else {
        values.push_back(RandomQLValue(type));
      }
      ++idx;
    }
    ASSERT_NO_FATALS((TestRowPacking<Packer, Decoder>(schema, values)));
  }
}

template <class Packer, class Decoder>
void TestRandom() {
  ThreadLocalRandom().seed(42);
  std::vector<DataType> supported_types = {
      DataType::INT32, DataType::INT64, DataType::STRING, DataType::BOOL, DataType::INT8,
      DataType::INT16, DataType::DOUBLE};
  for (int i = 1; i != 100; ++i) {
    std::vector<DataType> types;
    for (int j = 0; j != i; ++j) {
      types.push_back(RandomElement(supported_types));
    }
    ASSERT_NO_FATALS((TestPacking<Packer, Decoder>(types)));
  }
}

TEST(PackedRowTest, Random) {
  TestRandom<RowPackerV1, PackedRowDecoderV1>();
}

TEST(PackedRowTest, RandomV2) {
  TestRandom<RowPackerV2, PackedRowDecoderV2>();
}

// Packs a single value, e.g. a packed value of the other version the way compaction does when
// ysql_use_packed_row_v2 changes, and returns the value stored in the resulting row.
template <class Packer, class Decoder, class Value>
Result<std::string> Repack(
    const SchemaPacking& schema_packing, ColumnId column_id, Value value,
    VectorValueFormat vector_value_format) {
  constexpr int kVersion = 1;
  Packer packer(
      kVersion, schema_packing, std::numeric_limits<int64_t>::max(), Slice(),
      /* is_update= */ false, vector_value_format);
  SCHECK(VERIFY_RESULT(packer.AddValue(column_id, value, /* tail_size= */ 0)), IllegalState,
         "Value was not packed");
  auto packed = VERIFY_RESULT(packer.Complete());
  SCHECK_EQ(static_cast<ValueEntryType>(packed.consume_byte()), Decoder::kValueEntryType,
            IllegalState, "Unexpected packed row version");
  SCHECK_EQ(VERIFY_RESULT(FastDecodeUnsignedVarInt(&packed)), kVersion, IllegalState,
            "Unexpected schema version");
  Decoder decoder(schema_packing, packed.data());
  return decoder.FetchValue(0)->ToBuffer();
}

// A V1 vector value starts with the value type byte, a V2 vector value does not. Repacking
// between the versions has to add or strip it. See DB-23864.
TEST(PackedRowTest, RepackVector) {
  constexpr uint8_t kVectorData[] = {
      0x03, 0x00, 0x00, 0x00, 0x00, 0x40, 0x40, 0x40, 0x00, 0x40, 0x40, 0x40,
  };

  auto schema = ASSERT_RESULT(BuildSchema({DataType::VECTOR}, /* allow_nullable= */ false));
  SchemaPacking schema_packing(TableType::PGSQL_TABLE_TYPE, schema);
  const auto column_id = schema.column_id(schema.num_key_columns());

  LWQLValuePB ql_value(nullptr);
  ql_value.ref_binary_value(Slice(kVectorData, sizeof(kVectorData)));
  const auto vector_id = vector_index::VectorId::GenerateRandom();

  for (auto format : {VectorValueFormat::kLegacy, VectorValueFormat::kTyped}) {
    SCOPED_TRACE(Format("format: $0", format));
    DocVectorValue vector_value(format, ql_value, vector_id);
    ValueBuffer expected_v1;
    vector_value.PackToV1(&expected_v1);
    ValueBuffer expected_v2;
    vector_value.PackToV2(&expected_v2);

    auto value_v1 = ASSERT_RESULT((Repack<RowPackerV1, PackedRowDecoderV1>(
        schema_packing, column_id, PackedValueV2(expected_v2.AsSlice()), format)));
    ASSERT_EQ(Slice(value_v1).ToDebugHexString(), expected_v1.AsSlice().ToDebugHexString());

    auto value_v2 = ASSERT_RESULT((Repack<RowPackerV2, PackedRowDecoderV2>(
        schema_packing, column_id, PackedValueV1(expected_v1.AsSlice()), format)));
    ASSERT_EQ(Slice(value_v2).ToDebugHexString(), expected_v2.AsSlice().ToDebugHexString());

    // The schema missing value is DocDB encoded, i.e. starts with the value type byte.
    QLValuePB raw_value;
    raw_value.set_binary_value(kVectorData, sizeof(kVectorData));
    const auto missing_value = ASSERT_RESULT(EncodeVectorSchemaMissingValue(raw_value, format));
    const Slice encoded_missing_value(missing_value.binary_value());

    auto missing_v1 = ASSERT_RESULT((Repack<RowPackerV1, PackedRowDecoderV1>(
        schema_packing, column_id, missing_value, format)));
    ASSERT_EQ(Slice(missing_v1).ToDebugHexString(), encoded_missing_value.ToDebugHexString());

    auto missing_v2 = ASSERT_RESULT((Repack<RowPackerV2, PackedRowDecoderV2>(
        schema_packing, column_id, missing_value, format)));
    ASSERT_EQ(Slice(missing_v2).ToDebugHexString(),
              encoded_missing_value.WithoutPrefix(1).ToDebugHexString());
  }
}

TEST(PackedRowTest, PackWithLimitV2) {
  auto schema = ASSERT_RESULT(BuildSchema({DataType::STRING, DataType::INT64}));
  SchemaPacking schema_packing(TableType::PGSQL_TABLE_TYPE, schema);
  RowPackerV2 packer(0, schema_packing, 20, Slice());
  QLValuePB value;
  value.set_string_value(RandomHumanReadableString(42));
  // Packed row does not provide strict limit for the data.
  // It just tries to fit encoded row into the number of bytes close to the specified limit.
  ASSERT_FALSE(ASSERT_RESULT(packer.AddValue(schema_packing.column_packing_data(0).id, value)));
  value.set_int64_value(0x39);
  ASSERT_TRUE(ASSERT_RESULT(packer.AddValue(schema_packing.column_packing_data(1).id, value)));
  ASSERT_EQ(ASSERT_RESULT(packer.Complete()).ToDebugHexString(), "7C0001013900000000000000");
}

TEST(PackedRowTest, LongStringV2) {
  auto schema = ASSERT_RESULT(BuildSchema({DataType::STRING, DataType::STRING}));
  SchemaPacking schema_packing(TableType::PGSQL_TABLE_TYPE, schema);
  QLValuePB value1;
  value1.set_string_value(RandomHumanReadableString(0xffff));
  QLValuePB value2;
  value2.set_string_value(RandomHumanReadableString(32));
  TestRowPacking<RowPackerV2, PackedRowDecoderV2>(schema, {value1, value2});
  TestRowPacking<RowPackerV2, PackedRowDecoderV2>(schema, {value2, value1});
}

namespace {

// Columns taken out of a packed row decode as column values, a NULL one as kNullLow.
template <class Packer, class Decoder>
void TestPackedToColumnValue() {
  SchemaBuilder builder;
  ASSERT_OK(builder.AddHashKeyColumn("h", DataType::INT32));
  ASSERT_OK(builder.AddNullableColumn("i", DataType::INT64));
  ASSERT_OK(builder.AddNullableColumn("s", DataType::STRING));
  ASSERT_OK(builder.AddNullableColumn("n", DataType::STRING));
  auto schema = builder.Build();
  SchemaPacking schema_packing(TableType::PGSQL_TABLE_TYPE, schema);
  Packer packer(
      /* version= */ 0, schema_packing, std::numeric_limits<int64_t>::max(), Slice());
  std::array<QLValuePB, 3> values;
  values[0].set_int64_value(42);
  values[1].set_string_value("text");
  for (size_t i = 0; i != values.size(); ++i) {
    ASSERT_TRUE(ASSERT_RESULT(packer.AddValue(schema.column_id(i + 1), values[i])));
  }
  auto packed = ASSERT_RESULT(packer.Complete());
  packed.consume_byte();
  ASSERT_RESULT(FastDecodeUnsignedVarInt(&packed));
  Decoder decoder(schema_packing, packed.data());
  ValueBuffer buffer;
  for (size_t i = 0; i != values.size(); ++i) {
    auto column_value = ASSERT_RESULT(PackedToColumnValue(
        decoder.FetchValue(i), schema_packing.column_packing_data(i).data_type, buffer));
    PrimitiveValue decoded;
    ASSERT_OK(decoded.DecodeFromValue(column_value));
    if (IsNull(values[i])) {
      ASSERT_EQ(decoded.value_type(), ValueEntryType::kNullLow);
    } else {
      ASSERT_EQ(decoded, PrimitiveValue::FromQLValuePB(values[i])) << i;
    }
  }
}

} // namespace

TEST(PackedRowTest, PackedToColumnValue) {
  TestPackedToColumnValue<RowPackerV1, PackedRowDecoderV1>();
  TestPackedToColumnValue<RowPackerV2, PackedRowDecoderV2>();
}

TEST(PackedRowTest, UpdateFlagV2) {
  // Check that kIsUpdateFlag is correctly set in packed rows based on is_update parameter
  constexpr int kVersion = 1;

  struct TestCase {
    bool is_update;
    bool allow_nullable;
    bool has_null_value;
    uint8_t expected_flags;
    std::string description;
  };

  std::vector<TestCase> test_cases = {
      {false, false, false, 0, "INSERT without nulls"},
      {false, true, true, RowPackerV2::kHasNullsFlag, "INSERT with nulls"},
      {true, false, false, RowPackerV2::kIsUpdateFlag, "UPDATE without nulls"},
      {true, true, true, RowPackerV2::kIsUpdateFlag | RowPackerV2::kHasNullsFlag,
       "UPDATE with nulls"},
  };

  for (const auto& test_case : test_cases) {
    auto schema =
        ASSERT_RESULT(BuildSchema({DataType::INT32, DataType::STRING}, test_case.allow_nullable));
    SchemaPacking schema_packing(TableType::PGSQL_TABLE_TYPE, schema);

    RowPackerV2 packer(
        kVersion, schema_packing, std::numeric_limits<int64_t>::max(), Slice(),
        test_case.is_update);
    QLValuePB value1, value2;
    value1.set_int32_value(100);
    if (!test_case.has_null_value) {
      value2.set_string_value("test");
    }
    ASSERT_OK(packer.AddValue(schema_packing.column_packing_data(0).id, value1));
    ASSERT_OK(packer.AddValue(schema_packing.column_packing_data(1).id, value2));

    auto packed = ASSERT_RESULT(packer.Complete());

    // Parse header - value_slice should start after value type byte
    Slice value_slice = packed;
    auto value_type = static_cast<ValueEntryType>(value_slice.consume_byte());
    ASSERT_EQ(value_type, ValueEntryType::kPackedRowV2);

    auto header = ASSERT_RESULT(ParsePackedRowV2Header(value_slice));

    // Verify schema version
    ASSERT_EQ(header.schema_version, kVersion)
        << test_case.description << ", schema_version mismatch";

    // Verify flags match expected
    ASSERT_EQ(header.flags, test_case.expected_flags)
        << test_case.description
        << ", expected flags=" << static_cast<int>(test_case.expected_flags)
        << ", actual flags=" << static_cast<int>(header.flags);

    // Verify IsUpdate flag
    ASSERT_EQ(header.IsUpdate(), test_case.is_update)
        << test_case.description << ", header.IsUpdate() mismatch";
  }
}

// After a concurrent ALTER TABLE ... ADD COLUMN, YSQL can send an insert without the new columns.
// Each of them, not only the last one, should be packed with its missing value.
template <class Packer, class Decoder>
void TestCompleteWithMissingColumns() {
  SchemaBuilder builder;
  ASSERT_OK(builder.AddHashKeyColumn("h1", DataType::INT32));
  ASSERT_OK(builder.AddNullableColumn("v1", DataType::INT32));
  QLValuePB missing_bool;
  missing_bool.set_bool_value(false);
  ColumnSchema c1("c1", DataType::BOOL, ColumnKind::VALUE, Nullable::kTrue);
  c1.set_missing_value(missing_bool);
  ASSERT_OK(builder.AddColumn(c1));
  ASSERT_OK(builder.AddNullableColumn("c2", DataType::INT16));
  QLValuePB missing_int;
  missing_int.set_int64_value(42);
  ColumnSchema c3("c3", DataType::INT64, ColumnKind::VALUE, Nullable::kTrue);
  c3.set_missing_value(missing_int);
  ASSERT_OK(builder.AddColumn(c3));
  auto schema = builder.Build();

  constexpr int kVersion = 1;
  SchemaPacking schema_packing(TableType::PGSQL_TABLE_TYPE, schema);
  QLValuePB v1;
  v1.set_int32_value(7);
  auto pack = [&](size_t packed_size_limit) {
    Packer packer(
        kVersion, schema_packing, packed_size_limit, /* value_control_fields= */ Slice());
    EXPECT_TRUE(EXPECT_RESULT(packer.AddValue(schema_packing.column_packing_data(0).id, v1)));
    return EXPECT_RESULT(packer.Complete()).ToBuffer();
  };
  const auto full_row = pack(std::numeric_limits<int64_t>::max());
  Slice packed(full_row);
  ASSERT_EQ(static_cast<ValueEntryType>(packed.consume_byte()), Decoder::kValueEntryType);
  auto version = ASSERT_RESULT(FastDecodeUnsignedVarInt(&packed));
  ASSERT_EQ(version, kVersion);

  Decoder decoder(schema_packing, packed.data());
  const std::vector<QLValuePB> expected = {v1, missing_bool, QLValuePB(), missing_int};
  for (size_t i = 0; i != expected.size(); ++i) {
    const auto& column = schema.column(schema.num_key_columns() + i);
    SCOPED_TRACE(Format("column: $0", column.name()));
    auto value_slice = decoder.FetchValue(i);
    ASSERT_EQ(value_slice.IsNull(), IsNull(expected[i]));
    if (IsNull(expected[i])) {
      continue;
    }
    auto decoded_value = ASSERT_RESULT(UnpackPrimitiveValue(
        value_slice, column.type_info()->type));
    ASSERT_EQ(decoded_value, PrimitiveValue::FromQLValuePB(expected[i]));
  }

  // With the limit right after v1, every missing value goes over it and still gets packed.
  const auto v1_end = Decoder(schema_packing, packed.data()).FetchValue(0)->end();
  ASSERT_EQ(pack(v1_end - Slice(full_row).data()), full_row);
}

TEST(PackedRowTest, CompleteWithMissingColumns) {
  TestCompleteWithMissingColumns<RowPackerV1, PackedRowDecoderV1>();
}

TEST(PackedRowTest, CompleteWithMissingColumnsV2) {
  TestCompleteWithMissingColumns<RowPackerV2, PackedRowDecoderV2>();
}

template <class Packer>
std::string TestPackWithControlFields() {
  auto schema = EXPECT_RESULT(BuildSchema(
      {DataType::STRING, DataType::INT8}, /* allow_nullable= */ false));
  SchemaPacking schema_packing(TableType::PGSQL_TABLE_TYPE, schema);
  dockv::ValueControlFields control_fields;
  control_fields.ttl = MonoDelta::FromMicroseconds(1000);
  Packer packer(
      /* schema_version= */ 0, schema_packing, std::numeric_limits<size_t>::max(), control_fields);
  QLValuePB value;
  value.set_string_value("privet");
  EXPECT_TRUE(EXPECT_RESULT(packer.AddValue(schema_packing.column_packing_data(0).id, value)));
  value.set_int8_value(0x39);
  EXPECT_TRUE(EXPECT_RESULT(packer.AddValue(schema_packing.column_packing_data(1).id, value)));
  return EXPECT_RESULT(packer.Complete()).ToDebugHexString();
}

TEST(PackedRowTest, ControlFields) {
  ASSERT_EQ(TestPackWithControlFields<RowPackerV1>(), "74817A0007000000537072697665744800000039");
  ASSERT_EQ(TestPackWithControlFields<RowPackerV2>(), "74817C00000C70726976657439");
}

} // namespace yb::dockv
