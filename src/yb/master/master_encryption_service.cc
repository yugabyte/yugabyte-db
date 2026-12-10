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

#include <optional>

#include "yb/master/catalog_manager.h"
#include "yb/master/encryption_manager.h"
#include "yb/master/leader_epoch.h"
#include "yb/master/master_encryption.service.h"
#include "yb/master/master_service_base.h"
#include "yb/master/master_service_base-internal.h"
#include "yb/master/scoped_leader_shared_lock.h"

namespace yb {
namespace master {

namespace {

class MasterEncryptionServiceImpl : public MasterServiceBase, public MasterEncryptionIf {
 public:
  explicit MasterEncryptionServiceImpl(Master* master)
      : MasterServiceBase(master), MasterEncryptionIf(master->metric_entity()) {}

  MASTER_SERVICE_IMPL_ON_LEADER_WITH_LOCK(
    CatalogManager,
    (ChangeEncryptionInfo)
    (IsEncryptionEnabled)
    (SetEncryptionAlgorithm)
    (GetFullUniverseKeyRegistry)
  )

  // These respond once every tablet server has reported its key usage, instead of holding an RPC
  // thread while they do.
  void GetUniverseKeyUsage(
      const GetUniverseKeyUsageRequestPB* req, GetUniverseKeyUsageResponsePB* resp,
      rpc::RpcContext rpc) override {
    HandleUniverseKeyUsage(&CatalogManager::GetUniverseKeyUsage, req, resp, std::move(rpc));
  }

  void RemoveUniverseKeys(
      const RemoveUniverseKeysRequestPB* req, RemoveUniverseKeysResponsePB* resp,
      rpc::RpcContext rpc) override {
    HandleUniverseKeyUsage(&CatalogManager::RemoveUniverseKeys, req, resp, std::move(rpc));
  }

  MASTER_SERVICE_IMPL_ON_ALL_MASTERS(
    EncryptionManager,
    (GetUniverseKeyRegistry)
    (AddUniverseKeys)
    (HasUniverseKeyInMemory)
  )

 private:
  template <class Req, class Resp>
  void HandleUniverseKeyUsage(
      void (CatalogManager::*handler)(
          const Req*, Resp*, CoarseTimePoint, const LeaderEpoch&, StdStatusCallback),
      const Req* req, Resp* resp, rpc::RpcContext rpc) {
    std::optional<LeaderEpoch> epoch;
    {
      SCOPED_LEADER_SHARED_LOCK(leader_lock, server_->catalog_manager_impl());
      if (!leader_lock.CheckIsInitializedAndIsLeaderOrRespond(resp, &rpc)) {
        return;
      }
      epoch = leader_lock.epoch();
    }
    // Not under the leader lock: with no tablet server to ask, the handler finishes on this thread
    // and takes the lock itself.
    auto rpc_ptr = std::make_shared<rpc::RpcContext>(std::move(rpc));
    (server_->catalog_manager_impl()->*handler)(
        req, resp, rpc_ptr->GetClientDeadline(), *epoch,
        [resp, rpc_ptr](const Status& status) {
          CheckRespErrorOrSetUnknown(status, resp);
          rpc_ptr->RespondSuccess();
        });
  }
};

} // namespace

std::unique_ptr<rpc::ServiceIf> MakeMasterEncryptionService(Master* master) {
  return std::make_unique<MasterEncryptionServiceImpl>(master);
}

} // namespace master
} // namespace yb
