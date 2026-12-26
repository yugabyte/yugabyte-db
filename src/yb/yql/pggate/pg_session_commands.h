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
#include <cstdint>
#include <optional>
#include <unordered_set>
#include <vector>

#include "yb/gutil/macros.h"

#include "yb/tserver/pg_client.pb.h"

namespace yb::pggate {

// What happened in Postgres and the session in the tserver does not know yet, in the order it
// happened. Each command goes out once, with the next request that this process sends.
//
// The tserver runs the requests of one process in the order of their sequence numbers, so a command
// can be sent once. Parallel workers share the session and the counter of the numbers with their
// leader, but each process is a sequence of its own.
class PgSessionCommands {
 public:
  PgSessionCommands(std::atomic<uint64_t>& next_serial_no, bool is_parallel_worker);

  void BeginTransaction(uint64_t transaction);
  void StartDistributedTransaction(uint32_t isolation, uint64_t priority);
  void PickReadTime(uint64_t read_point);

  // Returns the command to fill in when the read point is new, and nullptr when it was created.
  tserver::PgSessionCommandPB::CreateReadPointPB* CreateReadPointIfNew(uint64_t read_point);

  // Postgres does not use read points with lower numbers after it began the current transaction.
  void SetOldestReadPoint(uint64_t read_point);

  // A parallel worker continues with the transaction and the read point of its leader.
  void InheritReadPoint(uint64_t read_point);

  // Moves the commands to a request. It should be sent after this.
  void MoveTo(tserver::PgSessionStepPB& step);

 private:
  void SetSequenceNum(tserver::PgSessionStepPB& step);

  std::atomic<uint64_t>& next_serial_no_;
  std::optional<uint64_t> last_serial_no_;
  const bool is_parallel_worker_;
  std::vector<tserver::PgSessionCommandPB> commands_;
  std::unordered_set<uint64_t> read_points_;

  DISALLOW_COPY_AND_ASSIGN(PgSessionCommands);
};

} // namespace yb::pggate
