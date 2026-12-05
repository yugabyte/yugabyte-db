// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.
//
// The following only applies to changes made to this file as part of YugabyteDB development.
//
// Portions Copyright (c) YugabyteDB, Inc.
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

#include <memory>
#include <optional>
#include <string>

#include "yb/client/client_fwd.h"
#include "yb/client/request_id_allocator.h"

#include "yb/common/cdr_metadata.h"
#include "yb/common/common_fwd.h"
#include "yb/common/common_types.pb.h"
#include "yb/common/origination_info.h"
#include "yb/common/pgsql_protocol.pb.h"
#include "yb/common/pgsql_protocol.messages.h"

#include "yb/dockv/partial_row.h"
#include "yb/common/read_hybrid_time.h"
#include "yb/common/retryable_request.h"
#include "yb/common/transaction.pb.h"

#include "yb/docdb/docdb_fwd.h"
#include "yb/dockv/partition.h"

#include "yb/rpc/rpc_fwd.h"

#include "yb/util/object_provider.h"
#include "yb/util/ref_cnt_buffer.h"

namespace yb::client {

namespace internal {
class Batcher;
class AsyncRpc;
class RemoteTablet;
}  // namespace internal

class YBSession;
class YBStatusCallback;
class YBTable;

YB_DEFINE_ENUM(OpGroup, (kWrite)(kLock)(kUnlock)(kLeaderRead)(kConsistentPrefixRead));

// A write or read operation operates on a single table and partial row.
// The YBOperation class itself allows the batcher to get to the
// generic information that it needs to process all write operations.
//
// On its own, the class does not represent any specific change and thus cannot
// be constructed independently.
//
// YBOperation also holds shared ownership of its YBTable to allow client's
// scope to end while the YBOperation is still alive.
class YBOperation {
 public:
  enum Type {
    // Redis opcodes.
    REDIS_WRITE = 4,
    REDIS_READ = 5,

    // CQL opcodes.
    QL_WRITE = 6,
    QL_READ = 7,

    // Postgresql opcodes.
    PGSQL_WRITE = 8,
    PGSQL_READ = 9,
    PGSQL_LOCK = 10,
  };
  virtual ~YBOperation();

  YBTableConstPtr table() const { return table_; }
  YBTablePtr mutable_table() const { return table_; }

  void ResetTable(const YBTablePtr& new_table);

  virtual std::string ToString() const = 0;
  virtual Type type() const = 0;
  virtual bool read_only() const = 0;
  virtual bool succeeded() const = 0;

  virtual OpGroup group() const {
    return read_only() ? OpGroup::kLeaderRead : OpGroup::kWrite;
  }

  virtual bool applied() {
    return succeeded();
  }

  virtual bool should_apply_intents(IsolationLevel isolation_level) {
    return !read_only() || isolation_level == IsolationLevel::SERIALIZABLE_ISOLATION;
  }

  const scoped_refptr<internal::RemoteTablet>& tablet() const {
    return tablet_;
  }

  void SetTablet(const scoped_refptr<internal::RemoteTablet>& tablet);

  // Resets tablet, so it will be re-resolved on applying this operation.
  void ResetTablet();

  const internal::RequestIdAllocation& retryable_request() const {
    return retryable_request_;
  }

  void set_retryable_request(const internal::RequestIdAllocation& request) {
    retryable_request_ = request;
  }

  void reset_retryable_request() {
    retryable_request_ = {};
  }

  // Returns the partition key of the operation.
  virtual Status GetPartitionKey(std::string* partition_key) const = 0;

  // Splits an operation whose rows span several table partitions into parts within one partition
  // each. Returns an empty vector when the operation does not need splitting.
  virtual Result<std::vector<YBOperationPtr>> SplitByPartitions() {
    return std::vector<YBOperationPtr>();
  }

  // Whether all rows of the operation belong to partition.
  virtual Result<bool> FitsPartition(const dockv::Partition& partition) const {
    return true;
  }

  // Invoked when the RPC carrying this operation has completed successfully.
  virtual void Executed() {}

  // The original operation that SplitByPartitions divided into parts, also for a part divided again
  // on a retry, or this operation itself. Use only to identify the operation: the original
  // operation could be already destroyed.
  virtual const YBOperation* SplitOrigin() const { return this; }

  // Whether this is an operation on one of the YSQL system catalog tables.
  bool IsYsqlCatalogOp() const;

  // Mark table this op is designated for as having stale partitions.
  void MarkTablePartitionListAsStale();

  // If partition_list_version is set YBSession guarantees that this operation instance won't
  // be applied to the tablet with a different table partition_list_version (meaning serving
  // different range of partition keys). If versions do not match YBSession will report
  // ClientError::kTablePartitionListVersionDoesNotMatch.
  // If partition_list_version is not set - no such check will be performed.
  void SetPartitionListVersion(PartitionListVersion partition_list_version) {
    partition_list_version_ = partition_list_version;
  }

  std::optional<PartitionListVersion> partition_list_version() const {
    return partition_list_version_;
  }

  int64_t GetQueryId() const { return reinterpret_cast<int64_t>(this); }

 protected:
  explicit YBOperation(const YBTablePtr& table, const ThreadSafeArenaPtr& arena);

  YBTablePtr table_;
  ThreadSafeArenaPtr arena_;

 private:
  scoped_refptr<internal::RemoteTablet> tablet_;

  std::optional<PartitionListVersion> partition_list_version_;

  // The retryable request the op was sent with, kept across the internal retries of the session,
  // so that a retry is sent with the same id and the server rejects the duplicate. The batcher
  // that owns the op finishes it.
  internal::RequestIdAllocation retryable_request_;

  DISALLOW_COPY_AND_ASSIGN(YBOperation);
};

//--------------------------------------------------------------------------------------------------
// YBRedis Operators.
//--------------------------------------------------------------------------------------------------

template <class ResponsePB>
class YBOperationBase : public YBOperation {
 public:
  const ResponsePB& response() const {
    EnsureResponse();
    return *response_;
  }

  ResponsePB& response() {
    EnsureResponse();
    return *response_;
  }

  void set_response(const RefCntBuffer& data_holder, ResponsePB* response) {
    LOG_IF(DFATAL, response_ != nullptr)
        << "Response already present: " << AsString(*response_);
    data_holder_ = data_holder;
    response_ = response;
  }

  void ResetResponse() {
    data_holder_.Reset();
    response_ = nullptr;
  }

 protected:
  explicit YBOperationBase(const YBTablePtr& table, const ThreadSafeArenaPtr& arena)
      : YBOperation(table, arena) {}

 private:
  void EnsureResponse() const {
    if (!response_) {
      response_ = arena_->NewArenaObject<ResponsePB>();
    }
  }

  RefCntBuffer data_holder_;
  mutable ResponsePB* response_ = nullptr;
};

class YBRedisOp : public YBOperationBase<LWRedisResponsePB> {
 public:
  explicit YBRedisOp(const YBTablePtr& table);

  virtual size_t space_used_by_request() const = 0;

  virtual uint16_t hash_code() const = 0;

  virtual std::string_view GetKey() const = 0;
};

class YBRedisWriteOp : public YBRedisOp {
 public:
  explicit YBRedisWriteOp(const YBTablePtr& table);

  // Note: to avoid memory copy, this RedisWriteRequestPB is moved into tserver WriteRequestPB
  // when the request is sent to tserver. It is restored after response is received from tserver
  // (see WriteRpc's constructor).
  const LWRedisWriteRequestPB& request() const { return *redis_write_request_; }
  LWRedisWriteRequestPB& request() { return *redis_write_request_; }

  LWRedisWriteRequestPB* mutable_request() { return redis_write_request_; }

  size_t space_used_by_request() const override;

  std::string ToString() const override;

  bool read_only() const override { return false; }
  bool succeeded() const override { return false; } // TODO(dtxn) implement

  uint16_t hash_code() const override;

  std::string_view GetKey() const override;

  Status GetPartitionKey(std::string* partition_key) const override;

 protected:
  Type type() const override { return REDIS_WRITE; }

 private:
  LWRedisWriteRequestPB* redis_write_request_;
};


class YBRedisReadOp : public YBRedisOp {
 public:
  explicit YBRedisReadOp(const YBTablePtr& table);

  // Note: to avoid memory copy, this RedisReadRequestPB is moved into tserver ReadRequestPB
  // when the request is sent to tserver. It is restored after response is received from tserver
  // (see ReadRpc's constructor).
  const LWRedisReadRequestPB& request() const { return *redis_read_request_; }
  size_t space_used_by_request() const override;

  LWRedisReadRequestPB* mutable_request() { return redis_read_request_; }

  std::string ToString() const override;

  bool read_only() const override { return true; }
  bool succeeded() const override { return false; } // TODO(dtxn) implement

  uint16_t hash_code() const override;

  std::string_view GetKey() const override;

  Status GetPartitionKey(std::string* partition_key) const override;

 protected:
  Type type() const override { return REDIS_READ; }
  OpGroup group() const override;

 private:
  LWRedisReadRequestPB* redis_read_request_;
};

//--------------------------------------------------------------------------------------------------
// YBCql Operators.
//--------------------------------------------------------------------------------------------------

class YBqlOp : public YBOperationBase<LWQLResponsePB> {
 public:
  ~YBqlOp();

  const RefCntSlice& rows_data() { return rows_data_; }

  void set_rows_data(const RefCntSlice& value) {
    rows_data_ = value;
  }

  bool succeeded() const override;

 protected:
  YBqlOp(const YBTablePtr& table, const ThreadSafeArenaPtr& arena);
  RefCntSlice rows_data_;
};

class YBqlWriteOp : public YBqlOp {
 public:
  YBqlWriteOp(
      const YBTablePtr& table, const ThreadSafeArenaPtr& arena, LWQLWriteRequestPB* request);
  ~YBqlWriteOp();

  // Note: to avoid memory copy, this QLWriteRequestPB is moved into tserver WriteRequestPB
  // when the request is sent to tserver. It is restored after response is received from tserver
  // (see WriteRpc's constructor).
  const LWQLWriteRequestPB& request() const { return *ql_write_request_; }

  LWQLWriteRequestPB* mutable_request() { return ql_write_request_; }

  std::string ToString() const override;

  bool read_only() const override { return false; };

  uint16_t GetHashCode() const;

  Status GetPartitionKey(std::string* partition_key) const override;

  // Does this operation read/write the static or primary row?
  bool ReadsStaticRow() const;
  bool ReadsPrimaryRow() const;
  bool WritesStaticRow() const;
  bool WritesPrimaryRow() const;

  void set_writes_static_row(const bool value) { writes_static_row_ = value; }
  void set_writes_primary_row(const bool value) { writes_primary_row_ = value; }

  void set_write_time_for_backfill(HybridTime value) {
    write_time_for_backfill_ = value;
  }

  HybridTime write_time_for_backfill() const {
    return write_time_for_backfill_;
  }

 protected:
  Type type() const override { return QL_WRITE; }

 private:
  friend class YBTable;
  static std::unique_ptr<YBqlWriteOp> NewInsert(
      const YBTablePtr& table, const ThreadSafeArenaPtr& arena);
  static std::unique_ptr<YBqlWriteOp> NewUpdate(
      const YBTablePtr& table, const ThreadSafeArenaPtr& arena);
  static std::unique_ptr<YBqlWriteOp> NewDelete(
      const YBTablePtr& table, const ThreadSafeArenaPtr& arena);
  LWQLWriteRequestPB* ql_write_request_;

  // Does this operation write to the static or primary row?
  bool writes_static_row_ = false;
  bool writes_primary_row_ = false;
  HybridTime write_time_for_backfill_;
};

// Hash and equal functions to define a set of write operations that do not overlap by their
// hash (or primary) keys.
struct YBqlWriteHashKeyComparator {
  size_t operator() (const YBqlWriteOpPtr& op) const;
  bool operator() (const YBqlWriteOpPtr& op1, const YBqlWriteOpPtr& op2) const;
};

struct YBqlWritePrimaryKeyComparator {
  size_t operator() (const YBqlWriteOpPtr& op) const;
  bool operator() (const YBqlWriteOpPtr& op1, const YBqlWriteOpPtr& op2) const;
};

class YBqlReadOp : public YBqlOp {
 public:
  ~YBqlReadOp();

  static std::unique_ptr<YBqlReadOp> NewSelect(
      const YBTablePtr& table, const ThreadSafeArenaPtr& arena);

  // Note: to avoid memory copy, this QLReadRequestPB is moved into tserver ReadRequestPB
  // when the request is sent to tserver. It is restored after response is received from tserver
  // (see ReadRpc's constructor).
  const LWQLReadRequestPB& request() const { return *ql_read_request_; }

  LWQLReadRequestPB* mutable_request() { return ql_read_request_; }

  std::string ToString() const override;

  bool read_only() const override { return true; };

  // Returns the partition key of the read request if it exists.
  // Also sets the hash_code and max_hash_code in the request.
  Status GetPartitionKey(std::string* partition_key) const override;

  YBConsistencyLevel yb_consistency_level() {
    return yb_consistency_level_;
  }

  void set_yb_consistency_level(const YBConsistencyLevel yb_consistency_level) {
    yb_consistency_level_ = yb_consistency_level;
  }

  std::vector<ColumnSchema> MakeColumnSchemasFromRequest() const;
  Result<qlexpr::QLRowBlock> MakeRowBlock() const;

  const ReadHybridTime& read_time() const { return read_time_; }
  void SetReadTime(const ReadHybridTime& value) { read_time_ = value; }

  void SetUsedReadTime(const ReadHybridTime& used_time, const TabletId& tablet);
  const ReadHybridTime& used_read_time() const { return used_read_time_; }
  const TabletId& used_tablet() const { return used_tablet_; }

 protected:
  Type type() const override { return QL_READ; }
  OpGroup group() const override;

 private:
  friend class YBTable;
  YBqlReadOp(
      const YBTablePtr& table, const ThreadSafeArenaPtr& arena, LWQLReadRequestPB* request);
  LWQLReadRequestPB* ql_read_request_;
  YBConsistencyLevel yb_consistency_level_;
  ReadHybridTime read_time_;
  ReadHybridTime used_read_time_;
  // The tablet that served this operation.
  TabletId used_tablet_;
};

std::vector<ColumnSchema> MakeColumnSchemasFromColDesc(
    const google::protobuf::RepeatedPtrField<QLRSColDescPB>& rscol_descs);
std::vector<ColumnSchema> MakeColumnSchemasFromColDesc(
    const ArenaList<LWQLRSColDescPB>& rscol_descs);

//--------------------------------------------------------------------------------------------------
// YB Postgresql Operators.
//--------------------------------------------------------------------------------------------------

class YBPgsqlOp : public YBOperationBase<LWPgsqlResponsePB> {
 public:

  bool succeeded() const override;

  bool applied() override;

  virtual std::optional<size_t> sidecar_index() const { return std::nullopt; }

 protected:
  YBPgsqlOp(const YBTablePtr& table, const ThreadSafeArenaPtr& arena);
};

class YBPgsqlOpSidecarBase : public YBPgsqlOp {
 public:
  std::optional<size_t> sidecar_index() const override {
      return sidecar_index_ < 0 ? std::nullopt : std::optional<size_t>(sidecar_index_);
  }

  void SetSidecarIndex(size_t idx) { sidecar_index_ = idx; }

  rpc::Sidecars& sidecars() const { return sidecars_; }

 protected:
  YBPgsqlOpSidecarBase(
      const YBTablePtr& table, const ThreadSafeArenaPtr& arena, rpc::Sidecars& sidecars);

 private:
  int64_t sidecar_index_ = -1;
  rpc::Sidecars& sidecars_;
};

class YBPgsqlWriteOp : public YBPgsqlOpSidecarBase {
 private:
  class PrivateTag {};

 public:
  YBPgsqlWriteOp(
      const YBTablePtr& table, const ThreadSafeArenaPtr& arena, rpc::Sidecars& sidecars,
      LWPgsqlWriteRequestPB* request = nullptr);

  // Creates a part of the split origin, with the given request.
  YBPgsqlWriteOp(const YBPgsqlWriteOp& origin, LWPgsqlWriteRequestPB* request, PrivateTag);

  // Note: to avoid memory copy, this PgsqlWriteRequestPB is moved into tserver WriteRequestPB
  // when the request is sent to tserver. It is restored after response is received from tserver
  // (see WriteRpc's constructor).
  const LWPgsqlWriteRequestPB& request() const { return *request_; }

  LWPgsqlWriteRequestPB* mutable_request() { return request_; }

  std::string ToString() const override;

  bool read_only() const override { return false; };

  void set_is_single_row_txn(bool is_single_row_txn) {
    is_single_row_txn_ = is_single_row_txn;
  }

  const HybridTime& write_time() const { return write_time_; }
  void SetWriteTime(const HybridTime& value) { write_time_ = value; }

  const CdrMetadata& cdr_metadata() const { return cdr_metadata_; }
  void SetCdrMetadata(const CdrMetadata& value) { cdr_metadata_ = value; }

  const OriginationInfo& origination_info() const { return origination_info_; }
  void SetOriginationInfo(const OriginationInfo& value) { origination_info_ = value; }

  Status GetPartitionKey(std::string* partition_key) const override;

  Result<std::vector<YBOperationPtr>> SplitByPartitions() override;

  Result<bool> FitsPartition(const dockv::Partition& partition) const override;

  void Executed() override;

  const YBOperation* SplitOrigin() const override;

  // The number of rows the operation writes.
  size_t NumRows() const;

  static YBPgsqlWriteOpPtr NewInsert(
      const YBTablePtr& table, const ThreadSafeArenaPtr& arena, rpc::Sidecars* sidecars);
  static YBPgsqlWriteOpPtr NewUpdate(
      const YBTablePtr& table, const ThreadSafeArenaPtr& arena, rpc::Sidecars* sidecars);
  static YBPgsqlWriteOpPtr NewDelete(
      const YBTablePtr& table, const ThreadSafeArenaPtr& arena, rpc::Sidecars* sidecars);
  static YBPgsqlWriteOpPtr NewFetchSequence(
      const YBTablePtr& table, const ThreadSafeArenaPtr& arena, rpc::Sidecars* sidecars);

 protected:
  Type type() const override { return PGSQL_WRITE; }

 private:
  struct SplitTarget;

  LWPgsqlWriteRequestPB* request_;
  bool own_request_;
  // Shared by an operation divided into parts by SplitByPartitions and all of its parts.
  std::shared_ptr<SplitTarget> split_target_;
  // Whether this operation should be run as a single row txn.
  // Else could be distributed transaction (or non-transactional) depending on target table type.
  bool is_single_row_txn_ = false;
  HybridTime write_time_;
  CdrMetadata cdr_metadata_;
  OriginationInfo origination_info_;
};

class YBPgsqlReadOp : public YBPgsqlOpSidecarBase {
 public:
  YBPgsqlReadOp(
      const YBTablePtr& table, const ThreadSafeArenaPtr& arena, rpc::Sidecars& sidecars,
      LWPgsqlReadRequestPB* request = nullptr);

  static YBPgsqlReadOpPtr NewSelect(
      const YBTablePtr& table, const ThreadSafeArenaPtr& arena, rpc::Sidecars* sidecars);

  // Note: to avoid memory copy, this PgsqlReadRequestPB is moved into tserver ReadRequestPB
  // when the request is sent to tserver. It is restored after response is received from tserver
  // (see ReadRpc's constructor).
  const LWPgsqlReadRequestPB& request() const { return *request_; }

  LWPgsqlReadRequestPB* mutable_request() { return request_; }

  std::string ToString() const override;

  bool read_only() const override { return true; };

  YBConsistencyLevel yb_consistency_level() {
    return yb_consistency_level_;
  }

  void set_yb_consistency_level(const YBConsistencyLevel yb_consistency_level) {
    yb_consistency_level_ = yb_consistency_level;
  }

  bool force_snapshot_read() const { return force_snapshot_read_; }
  void set_force_snapshot_read() { force_snapshot_read_ = true; }

  std::vector<ColumnSchema> MakeColumnSchemasFromRequest() const;

  bool should_apply_intents(IsolationLevel isolation_level) override;
  void SetUsedReadTime(const ReadHybridTime& used_time, const TabletId& tablet);
  const ReadHybridTime& used_read_time() const { return used_read_time_; }
  const TabletId& used_tablet() const { return used_tablet_; }

  Status GetPartitionKey(std::string* partition_key) const override;

  // Table behind request_->index_request(); resolved only when the request is being traced.
  void set_index_table(const YBTablePtr& table) { index_table_ = table; }
  const YBTablePtr& index_table() const { return index_table_; }

 protected:
  Type type() const override { return PGSQL_READ; }
  OpGroup group() const override;

 private:
  LWPgsqlReadRequestPB* request_;
  bool own_request_;
  YBConsistencyLevel yb_consistency_level_ = YBConsistencyLevel::STRONG;
  bool force_snapshot_read_ = false;
  ReadHybridTime used_read_time_;
  // The tablet that served this operation.
  TabletId used_tablet_;
  YBTablePtr index_table_;
};

class YBPgsqlLockOp : public YBPgsqlOp {
 public:
  explicit YBPgsqlLockOp(const YBTablePtr& table);

  bool read_only() const override { return false; };
  std::string ToString() const override;

  Status GetPartitionKey(std::string* partition_key) const override;

  LWPgsqlLockRequestPB* mutable_request() { return &request_; }

  static YBPgsqlLockOpPtr NewLock(const YBTablePtr& table);
  static YBPgsqlLockOpPtr NewUnlock(const YBTablePtr& table);

 private:
  Type type() const override { return PGSQL_LOCK; }
  OpGroup group() const override;

  LWPgsqlLockRequestPB& request_;
};

// This class is not thread-safe, though different YBNoOp objects on
// different threads may share a single YBTable object.
class YBNoOp {
 public:
  // Initialize the NoOp request object. The given 'table' object must remain valid
  // for the lifetime of this object.
  explicit YBNoOp(const YBTablePtr& table);

  // Executes a no-op request against the tablet server on which the row specified
  // by "key" lives.
  Status Execute(YBClient* client, const dockv::YBPartialRow& key);
 private:
  const YBTablePtr table_;

  DISALLOW_COPY_AND_ASSIGN(YBNoOp);
};

Status InitPartitionKey(
    const Schema& schema, const dockv::PartitionSchema& partition_schema,
    LWPgsqlReadRequestPB* request);

Status InitPartitionKey(
    const Schema& schema, const dockv::PartitionSchema& partition_schema,
    LWPgsqlWriteRequestPB* request);

Status GetRangePartitionBounds(
    const Schema& schema,
    const PgsqlReadRequestPB& request,
    dockv::KeyEntryValues* lower_bound,
    dockv::KeyEntryValues* upper_bound);

Status GetRangePartitionBounds(
    const Schema& schema,
    const LWPgsqlReadRequestPB& request,
    dockv::KeyEntryValues* lower_bound,
    dockv::KeyEntryValues* upper_bound);

bool IsTolerantToPartitionsChange(const YBOperation& op);

}  // namespace yb::client
