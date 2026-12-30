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
#include <memory>
#include <optional>
#include <vector>

#include "yb/common/transaction.pb.h"

#include "yb/tserver/pg_client.pb.h"

namespace yb::pggate {

// The front of the operation buffer: the ops that change the transaction in the session of the
// tserver (see PgPerformOpPB) and wait for the next Perform. The buffered writes are the rest of
// it. All ops here go before them, because pggate sends the writes before the read point changes.
//
// Each op is added when it happens, and sent once. If its Perform fails, it comes back.
class PgSessionOps : public std::enable_shared_from_this<PgSessionOps> {
 public:
  struct Op {
    uint64_t id;
    tserver::PgPerformOpPB pb;
  };
  using Ops = std::vector<Op>;

  // The ops of a Perform, until its response arrives.
  class Sent {
   public:
    Sent() = default;
    Sent(std::shared_ptr<PgSessionOps> owner, Ops&& ops)
        : owner_(std::move(owner)), ops_(std::move(ops)) {}

    const Ops& ops() const { return ops_; }
    // It is not known whether the session ran them. Running an op again changes nothing.
    void PutBack();

   private:
    std::shared_ptr<PgSessionOps> owner_;
    Ops ops_;
  };

  void BeginTransaction(uint64_t number, uint64_t oldest_read_point);
  // A parallel worker continues with the transaction of its leader. The leader's ops can still be
  // on their way, so the worker says again what it needs.
  void JoinTransaction(uint64_t number, uint64_t oldest_read_point);
  void BeginDistributedTransaction(IsolationLevel isolation, uint64_t priority);
  // What was not sent about the transaction is not needed anymore.
  void EndTransaction();

  // Requests continue with the new read point, unless it belongs to the catalog snapshot.
  void CreateReadPoint(
      uint64_t number, const tserver::PgReadTimePB& read_time, bool is_catalog_snapshot);
  // The next request uses this read point, and gets its read time this way if it has none.
  void SwitchReadPoint(uint64_t number, const tserver::PgReadTimePB& read_time);
  void CloseReadPoint(uint64_t number);
  void InheritReadLimits(uint64_t number, uint64_t from);

  bool empty() const { return ops_.empty(); }
  Sent Take();

 private:
  tserver::PgPerformOpPB& Add();
  void EraseUnneeded(Ops& ops) const;

  Ops ops_;
  uint64_t last_id_ = 0;
  // Ops that begin a transaction are not needed if they are older than this one.
  uint64_t transaction_start_id_ = 0;
  uint64_t oldest_read_point_ = 0;

  bool is_parallel_worker_ = false;

  // The read point that requests continue with, and how it gets its read time.
  std::optional<uint64_t> read_point_;
  tserver::PgReadTimePB read_time_;
};

} // namespace yb::pggate
