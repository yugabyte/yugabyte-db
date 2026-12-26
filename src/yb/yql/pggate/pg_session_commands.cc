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

#include "yb/yql/pggate/pg_session_commands.h"

#include <utility>

#include "yb/util/flags.h"
#include "yb/util/logging.h"

DECLARE_bool(TEST_emulate_op_lost_on_write);

namespace yb::pggate {

PgSessionCommands::PgSessionCommands(
    std::atomic<uint64_t>& next_serial_no, bool is_parallel_worker)
    : next_serial_no_(next_serial_no), is_parallel_worker_(is_parallel_worker) {}

void PgSessionCommands::BeginTransaction(uint64_t transaction) {
  // The transaction of the session is that of the leader. A worker has local transactions too,
  // while it starts and stops.
  if (is_parallel_worker_) {
    return;
  }
  // What was not sent about the transaction before this one does not matter anymore.
  for (const auto& command : commands_) {
    if (command.has_create_read_point()) {
      read_points_.erase(command.create_read_point().read_point());
    }
  }
  commands_.clear();
  commands_.emplace_back().mutable_begin_transaction()->set_transaction(transaction);
}

void PgSessionCommands::StartDistributedTransaction(uint32_t isolation, uint64_t priority) {
  auto& start = *commands_.emplace_back().mutable_start_distributed_transaction();
  start.set_isolation(isolation);
  start.set_priority(priority);
}

void PgSessionCommands::PickReadTime(uint64_t read_point) {
  commands_.emplace_back().mutable_pick_read_time()->set_read_point(read_point);
}

tserver::PgSessionCommandPB::CreateReadPointPB* PgSessionCommands::CreateReadPointIfNew(
    uint64_t read_point) {
  if (!read_points_.insert(read_point).second) {
    return nullptr;
  }
  auto* create = commands_.emplace_back().mutable_create_read_point();
  create->set_read_point(read_point);
  return create;
}

void PgSessionCommands::SetOldestReadPoint(uint64_t read_point) {
  if (commands_.empty() || !commands_.front().has_begin_transaction()) {
    return;
  }
  commands_.front().mutable_begin_transaction()->set_oldest_read_point(read_point);
  std::erase_if(read_points_, [read_point](auto number) { return number < read_point; });
}

void PgSessionCommands::InheritReadPoint(uint64_t read_point) {
  commands_.clear();
  read_points_ = {read_point};
}

void PgSessionCommands::MoveTo(tserver::PgSessionStepPB& step) {
  SetSequenceNum(step);
  for (auto& command : commands_) {
    *step.add_commands() = std::move(command);
  }
  commands_.clear();
}

void PgSessionCommands::SetSequenceNum(tserver::PgSessionStepPB& step) {
  auto& sequence_num = *step.mutable_sequence_num();
  if (last_serial_no_) {
    sequence_num.mutable_predecessor_serial_no()->set_value(*last_serial_no_);
  }
  last_serial_no_ = next_serial_no_.fetch_add(1, std::memory_order_acq_rel);
  sequence_num.set_serial_no(*last_serial_no_);
}

} // namespace yb::pggate
