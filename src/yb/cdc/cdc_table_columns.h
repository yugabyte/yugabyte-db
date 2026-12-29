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

#include <array>
#include <cstddef>

#include "yb/common/value.messages.h"

namespace yb::cdc {

// A column of the CDC table, public.pg_yb_cdc_changes.
struct CdcTableColumn {
  const char* name;
  // As in the CREATE TABLE statement that the master runs.
  const char* sql_type;
  // How the column is stored in DocDB.
  DataType type;
};

// The columns of the CDC table, in their order. The master creates the table from this list and
// checks an existing table against it; the CDC table pollers write the key in this order.
//
// The first kCdcTableNumKeyColumns are the primary key. The first of them is hashed, the others are
// ascending: the walsender reads the changes of a bucket in the order of the key.
//
// transaction_id is the nil UUID for single shard transactions, which have no transaction id.
// row_ybctid is the ybctid of the changed row: a column cannot be named ybctid, which is a system
// column. aborted_subtxns holds the subtransactions of the transaction rolled back to a savepoint,
// as the little endian uint32s of a SubtxnSetPB, only with transactional DDL.
inline constexpr std::array<CdcTableColumn, 13> kCdcTableColumns = {{
    {"bucket_id", "INT NOT NULL", DataType::INT32},
    {"commit_time", "BIGINT NOT NULL", DataType::INT64},
    {"transaction_id", "UUID NOT NULL", DataType::BINARY},
    {"record_time", "BIGINT NOT NULL", DataType::INT64},
    {"write_id", "BIGINT NOT NULL", DataType::INT64},
    {"relfilenode", "OID NOT NULL", DataType::UINT32},
    {"row_ybctid", "BYTEA NOT NULL", DataType::BINARY},
    {"table_oid", "OID NOT NULL", DataType::UINT32},
    {"origin_id", "INT", DataType::INT32},
    {"op", "CHAR(1) NOT NULL", DataType::STRING},
    {"before", "BYTEA", DataType::BINARY},
    {"after", "BYTEA", DataType::BINARY},
    {"aborted_subtxns", "BYTEA", DataType::BINARY},
}};

inline constexpr size_t kCdcTableNumKeyColumns = 7;

// The changes are spread over this many values of bucket_id, from 0. The walsender's reader lists
// them all (YB_TABLE_READER_NUM_BUCKETS in yb_virtual_wal_table_reader.c), and loses the rows of
// any bucket it doesn't list.
inline constexpr int32_t kCdcTableNumBuckets = 256;

}  // namespace yb::cdc
