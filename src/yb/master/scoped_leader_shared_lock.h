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

#pragma once

#include <chrono>
#include <shared_mutex>
#include <string>
#include <unordered_map>

#include "yb/common/opid.h"

#include "yb/master/leader_epoch.h"
#include "yb/master/master_fwd.h"

#include "yb/rpc/service_if.h"

#include "yb/util/logging.h"
#include "yb/util/rw_mutex.h"
#include "yb/util/status.h"

namespace yb {
namespace master {

// Takes the leader shared lock and returns the failure Status from the enclosing function if the
// catalog manager is not initialized or this master is not the ready leader. Past this statement
// the lock is held and epoch() is valid. Usable only in functions returning Status or Result.
// The returned Status carries MasterErrorPB::NOT_THE_LEADER, so an RPC handler that returns it
// makes the client retry on the new leader.
//
// Status CatalogManager::DoSomethingAsLeader() {
//   SCOPED_LEADER_SHARED_LOCK(l, this);
//   return DoSomething(l.epoch());
// }
#define SCOPED_LEADER_SHARED_LOCK(lock_name, ...) \
    SCOPED_LEADER_SHARED_LOCK_UNCHECKED(lock_name, __VA_ARGS__); \
    RETURN_NOT_OK(lock_name.CheckIsInitializedAndIsLeader())

// Constructs the lock object without checking it: the lock may not be held and this master may not
// be the leader. Only for callers that cannot return a Status (RPC entry points, which respond
// through the Check...OrRespond methods), that must tell an uninitialized catalog manager from a
// non-leader one, that must return or report their own failure status (e.g. the object lock
// manager's IllegalState(kNotTheMasterLeader), which FillErrorIfRequired matches), or that must
// keep the lock held while reacting to the loss of leadership. The caller must check
// catalog_status() / leader_status() before relying on either.
//
// void MasterServiceImpl::CreateTable(const CreateTableRequestPB* req,
//                                     CreateTableResponsePB* resp,
//                                     rpc::RpcContext* rpc) {
//   SCOPED_LEADER_SHARED_LOCK_UNCHECKED(l, server_->catalog_manager_impl());
//   if (!l.CheckIsInitializedAndIsLeaderOrRespond(resp, rpc)) {
//     return;
//   }
//
//   Status s = server_->catalog_manager()->CreateTable(req, resp, rpc);
//   CheckRespErrorOrSetUnknown(s, resp);
//   rpc.RespondSuccess();
// }
#define SCOPED_LEADER_SHARED_LOCK_UNCHECKED(lock_name, ...) \
    ::yb::master::ScopedLeaderSharedLock lock_name( \
        __VA_ARGS__, __FILE__, __LINE__, __func__)

// Scoped "shared lock" to serialize master leader elections.
//
// While in scope, blocks the catalog manager in the event that it becomes
// the leader of its Raft configuration and needs to reload its persistent
// metadata. Once destroyed, the catalog manager is unblocked.
//
// Instantiate it through the macros above, which capture context information for logging and
// debugging.
class ScopedLeaderSharedLock {
 public:
  // Creates a new shared lock, acquiring the catalog manager's leader_mutex_
  // for reading in the process. The lock is released when this object is
  // destroyed.
  //
  // 'catalog' must outlive this object.
  ScopedLeaderSharedLock(
      CatalogManager* catalog,
      const char* file_name,
      int line_number,
      const char* function_name) :
      ScopedLeaderSharedLock(catalog, OpId::kUnknownTerm, file_name, line_number, function_name) {}

  ScopedLeaderSharedLock(
      CatalogManager* catalog,
      int64_t expected_term,
      const char* file_name,
      int line_number,
      const char* function_name);

  ~ScopedLeaderSharedLock();

  void Unlock();

  // General status of the catalog manager. If not OK (e.g. the catalog
  // manager is still being initialized), all operations are illegal and
  // leader_status() should not be trusted.
  const Status& catalog_status() const { return catalog_status_; }

  // Leadership status of the catalog manager. If not OK, the catalog
  // manager is not the leader, but some operations may still be legal.
  const Status& leader_status() const {
    DCHECK(catalog_status_.ok());
    return leader_status_;
  }

  // First non-OK status of the catalog manager, adhering to the checking
  // order specified above.
  const Status& first_failed_status() const {
    if (!catalog_status_.ok()) {
      return catalog_status_;
    }
    return leader_status_;
  }

  // Is the catalog manager initialized and is it the leader of its Raft configuration.
  bool IsInitializedAndIsLeader() const { return first_failed_status().ok(); }

  // OK if IsInitializedAndIsLeader(), else first_failed_status() with
  // MasterErrorPB::NOT_THE_LEADER attached.
  Status CheckIsInitializedAndIsLeader() const;

  // String representation of first non-OK status. Should only be called when first_failed_status()
  // is not ok.
  std::string failed_status_string() const {
    if (!catalog_status_.ok()) {
      return "Catalog status failure: " + catalog_status_.ToString();
    }

    DCHECK(!leader_status_.ok());
    if (!leader_status_.ok()) {
      return "Leader status failure: " + leader_status_.ToString();
    }

    return "Status success.";
  }

  const LeaderEpoch& epoch() const {
    return epoch_;
  }

  // Check that the catalog manager is initialized. It may or may not be the
  // leader of its Raft configuration.
  //
  // If not initialized, writes the corresponding error to 'resp',
  // responds to 'rpc', and returns false.
  template<typename RespClass>
  bool CheckIsInitializedOrRespond(RespClass* resp, rpc::RpcContext* rpc);

  // Check that the catalog manager is initialized and that it is the leader
  // of its Raft configuration. Initialization status takes precedence over
  // leadership status.
  //
  // If not initialized or if not the leader, writes the corresponding error
  // to 'resp', responds to 'rpc', and returns false.
  template<typename RespClass>
  bool CheckIsInitializedAndIsLeaderOrRespond(RespClass* resp, rpc::RpcContext* rpc);

  // TServer API variant of above class to set appropriate error codes.
  template<typename RespClass>
  bool CheckIsInitializedAndIsLeaderOrRespondTServer(RespClass* resp, rpc::RpcContext* rpc);

  // If set_error is false, then the error field of resp should not be set.
  template<typename RespClass>
  bool CheckIsInitializedOrRespondTServer(RespClass* resp, rpc::RpcContext* rpc,
                                          bool set_error = true);

  // The term of the leader when the lock was acquired.
  int64_t GetLeaderReadyTerm() const;

 private:
  template<typename RespClass, typename ErrorClass>
  bool CheckIsInitializedAndIsLeaderOrRespondInternal(RespClass* resp, rpc::RpcContext* rpc);

  template<typename RespClass, typename ErrorClass>
  bool CheckIsInitializedOrRespondInternal(RespClass* resp, rpc::RpcContext* rpc,
                                           bool set_error = true);

  Status Lock();

  CatalogManager* catalog_;
  std::shared_lock<RWMutex> leader_shared_lock_;
  Status catalog_status_;
  Status leader_status_;
  std::chrono::steady_clock::time_point start_;
  LeaderEpoch epoch_;

  const char* file_name_;
  int line_number_;
  const char* function_name_;
};

}  // namespace master
}  // namespace yb
