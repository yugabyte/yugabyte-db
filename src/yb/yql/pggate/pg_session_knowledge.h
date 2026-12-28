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

#include <cstdint>

namespace yb::pggate {

// What PgClientSession knows of the transaction, from the commands that it has executed (see
// PgSessionCommandPB). Each command is sent once, so pggate has to remember this.
struct SessionKnowledge {
  // Changes when the session forgets, so that a late response to an earlier request is ignored.
  uint64_t generation = 0;
  // 0 if it knows no open transaction.
  uint64_t txn = 0;
  bool has_docdb_txn = false;
  uint64_t read_point = 0;
  // Does the read point have a read time for sure? If a tablet has to pick it, it may not have one.
  bool has_read_time = false;
  bool is_read_restart_retry = false;
};

} // namespace yb::pggate
