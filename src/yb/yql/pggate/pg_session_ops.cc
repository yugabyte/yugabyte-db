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

#include "yb/yql/pggate/pg_session_ops.h"

#include <algorithm>
#include <utility>

#include "yb/util/logging.h"

namespace yb::pggate {

namespace {

bool IsBegin(const tserver::PgPerformOpPB& op) {
  return op.has_begin_transaction() || op.has_begin_distributed_transaction();
}

// The read point that the op is about.
std::optional<uint64_t> ReadPointOf(const tserver::PgPerformOpPB& op) {
  using Op = tserver::PgPerformOpPB;
  switch (op.op_case()) {
    case Op::kCreateReadPoint: return op.create_read_point().number();
    case Op::kSwitchReadPoint: return op.switch_read_point().number();
    case Op::kCloseReadPoint: return op.close_read_point().number();
    case Op::kInheritReadLimits: return op.inherit_read_limits().number();
    default: return std::nullopt;
  }
}

bool IsSame(const tserver::PgReadTimePB& lhs, const tserver::PgReadTimePB& rhs) {
  return lhs.SerializeAsString() == rhs.SerializeAsString();
}

} // namespace

void PgSessionOps::Sent::PutBack() {
  if (!owner_) {
    return;
  }
  owner_->EraseUnneeded(ops_);
  auto& ops = owner_->ops_;
  ops.insert(ops.begin(), std::move_iterator(ops_.begin()), std::move_iterator(ops_.end()));
  // Several Performs can be on their way, and fail in any order.
  std::ranges::sort(ops, {}, &Op::id);
  ops_.clear();
  // The next request says again how its read point gets its read time.
  owner_->read_point_.reset();
}

void PgSessionOps::BeginTransaction(uint64_t number, uint64_t oldest_read_point) {
  EndTransaction();
  oldest_read_point_ = oldest_read_point;
  EraseUnneeded(ops_);
  read_point_.reset();
  auto& begin = *Add().mutable_begin_transaction();
  begin.set_number(number);
  begin.set_oldest_read_point(oldest_read_point);
}

void PgSessionOps::BeginDistributedTransaction(IsolationLevel isolation, uint64_t priority) {
  auto& begin = *Add().mutable_begin_distributed_transaction();
  begin.set_isolation(isolation);
  begin.set_priority(priority);
}

void PgSessionOps::EndTransaction() {
  transaction_start_id_ = last_id_ + 1;
  EraseUnneeded(ops_);
}

void PgSessionOps::CreateReadPoint(
    uint64_t number, const tserver::PgReadTimePB& read_time, bool is_catalog_snapshot) {
  if (!is_catalog_snapshot) {
    read_point_ = number;
    read_time_ = read_time;
  }
  auto& create = *Add().mutable_create_read_point();
  create.set_number(number);
  *create.mutable_read_time() = read_time;
}

void PgSessionOps::SwitchReadPoint(uint64_t number, const tserver::PgReadTimePB& read_time) {
  if (read_point_ == number && IsSame(read_time_, read_time)) {
    return;
  }
  read_point_ = number;
  read_time_ = read_time;
  // Nothing was sent since the last switch, so nothing used that one.
  std::erase_if(ops_, [](const auto& op) { return op.pb.has_switch_read_point(); });
  const auto create = std::ranges::find_if(ops_, [number](const auto& op) {
    return op.pb.has_create_read_point() && op.pb.create_read_point().number() == number;
  });
  if (create != ops_.end()) {
    *create->pb.mutable_create_read_point()->mutable_read_time() = read_time;
    return;
  }
  // Nobody created read point 0, which is for a request outside of a transaction.
  if (number == 0 || is_parallel_worker_) {
    CreateReadPoint(number, read_time, /* is_catalog_snapshot= */ false);
    return;
  }
  auto& switch_read_point = *Add().mutable_switch_read_point();
  switch_read_point.set_number(number);
  *switch_read_point.mutable_read_time() = read_time;
}

void PgSessionOps::CloseReadPoint(uint64_t number) {
  // A function can take many snapshots without sending a request, so the ops must not pile up.
  const auto is_known_to_session = std::ranges::none_of(ops_, [number](const auto& op) {
    return op.pb.has_create_read_point() && op.pb.create_read_point().number() == number;
  });
  std::erase_if(ops_, [number](const auto& op) { return ReadPointOf(op.pb) == number; });
  if (read_point_ == number) {
    read_point_.reset();
  }
  if (is_known_to_session) {
    Add().mutable_close_read_point()->set_number(number);
  }
}

void PgSessionOps::InheritReadLimits(uint64_t number, uint64_t from) {
  auto& inherit = *Add().mutable_inherit_read_limits();
  inherit.set_number(number);
  inherit.set_from(from);
}

void PgSessionOps::JoinTransaction(uint64_t number, uint64_t oldest_read_point) {
  // This process did not use them for the leader's transaction.
  ops_.clear();
  is_parallel_worker_ = true;
  BeginTransaction(number, oldest_read_point);
}

PgSessionOps::Sent PgSessionOps::Take() {
  return {shared_from_this(), std::exchange(ops_, {})};
}

tserver::PgPerformOpPB& PgSessionOps::Add() {
  return ops_.emplace_back(Op{.id = ++last_id_, .pb = {}}).pb;
}

void PgSessionOps::EraseUnneeded(Ops& ops) const {
  std::erase_if(ops, [this](const auto& op) {
    return (IsBegin(op.pb) && op.id < transaction_start_id_) ||
           ReadPointOf(op.pb).value_or(oldest_read_point_) < oldest_read_point_;
  });
}

} // namespace yb::pggate
