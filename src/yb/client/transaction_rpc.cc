//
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
//

#include "yb/client/transaction_rpc.h"

#include <boost/preprocessor/cat.hpp>

#include "yb/ash/wait_state.h"

#include "yb/client/client.h"
#include "yb/client/tablet_rpc.h"

#include "yb/common/transaction.h"

#include "yb/rpc/rpc.h"
#include "yb/rpc/rpc_controller.h"

#include "yb/tserver/tserver_service.pb.h"
#include "yb/tserver/tserver_service.proxy.h"

#include "yb/util/trace.h"

using namespace std::literals;

namespace yb {
namespace client {

namespace {

// A new wait state with a copy of the current one's metadata, so that an RPC which may outlive
// its issuer never holds or updates the issuer's wait state.
ash::WaitStateInfoPtr CopyCurrentAshMetadata() {
  auto result = ash::WaitStateInfo::CreateIfAshIsEnabled<ash::WaitStateInfo>();
  if (result) {
    if (const auto& current = ash::WaitStateInfo::CurrentWaitState()) {
      result->UpdateMetadata(current->metadata());
    }
  }
  return result;
}

class TransactionRpcBase : public rpc::Rpc, public internal::TabletRpc {
 public:
  TransactionRpcBase(CoarseTimePoint deadline,
                     internal::RemoteTablet* tablet,
                     YBClient* client)
      : rpc::Rpc(deadline, client->messenger(), &client->proxy_cache()),
        invoker_(false /* local_tserver_only */,
                 false /* consistent_prefix */,
                 client,
                 this,
                 this,
                 tablet,
                 /* table =*/ nullptr,
                 mutable_retrier(),
                 trace_.get()) {
  }

  virtual ~TransactionRpcBase() {}

  void SendRpc() override {
    // Retries run on threads that carry no wait state. Tablet lookups and sends, on every attempt,
    // use this RPC's copy of the issuer's ASH metadata, never the issuer's own wait state.
    ADOPT_WAIT_STATE(wait_state_);
    invoker_.Execute(tablet_id());
  }

  void Finished(const Status& status) override {
    Status new_status = status;
    if (invoker_.Done(&new_status)) {
      auto retain_self = shared_from_this();
      InvokeCallback(new_status);
    }
  }

  // TODO(dtxn)
  void Failed(const Status& status) override {}

  void Abort() override {
    rpc::Rpc::Abort();
  }

  internal::TabletInvoker& GetInvoker() {
    return invoker_;
  }

 private:
  void SendRpcToTserver(int attempt_num) override {
    InvokeAsync(invoker_.proxy().get(),
                PrepareController(),
                std::bind(&TransactionRpcBase::Finished, this, Status::OK()));
  }

  virtual void InvokeCallback(const Status& status) = 0;
  virtual const TabletId& tablet_id() const = 0;
  virtual void InvokeAsync(tserver::TabletServerServiceProxy* proxy,
                           rpc::RpcController* controller,
                           rpc::ResponseCallback callback) = 0;

  internal::TabletInvoker invoker_;
  const ash::WaitStateInfoPtr wait_state_ = CopyCurrentAshMetadata();
};

// UpdateTransactionRpc is used to call UpdateTransaction remote method of appropriate tablet.
template <class Traits>
class TransactionRpc : public TransactionRpcBase {
 public:
  TransactionRpc(CoarseTimePoint deadline,
                 internal::RemoteTablet* tablet,
                 YBClient* client,
                 typename Traits::Request* req,
                 typename Traits::Callback callback)
      : TransactionRpcBase(deadline, tablet, client),
        callback_(std::move(callback)) {
    req_.Swap(req);
    TRACE_TO(trace_, Traits::kName);
  }

  virtual ~TransactionRpc() {}

  TabletServerErrorPtr response_error() const override {
    return TabletServerErrorPtr(resp_.has_error() ? &resp_.error() : nullptr);
  }

  bool RefreshMetaCacheWithResponse() override {
    if constexpr (tserver::HasTabletConsensusInfo<typename Traits::Response>::value) {
      DCHECK(client::internal::CheckIfConsensusInfoUnexpectedlyMissing(req_, resp_));
      if (resp_.has_tablet_consensus_info()) {
        return GetInvoker().RefreshTabletInfoWithConsensusInfo(resp_.tablet_consensus_info());
      }
      VLOG(1) << "Partial refresh of tablet for " << Traits::kName
              << " RPC failed because the response did not "
                 "have a tablet_consensus_info: " << AsString(resp_);
    }
    return false;
  }

  void SetRequestRaftConfigOpidIndex(int64_t opid_index) override {
    if constexpr (tserver::HasRaftConfigOpidIndex<typename Traits::Request>::value) {
      req_.set_raft_config_opid_index(opid_index);
    }
  }

 private:
  const std::string& tablet_id() const override {
    return req_.tablet_id();
  }

  std::string ToString() const override {
    return Format("$0: $1, retrier: $2", Traits::kName, req_, retrier());
  }

  void InvokeCallback(const Status& status) override {
    Traits::CallCallback(callback_, status, req_, resp_);
  }

  void InvokeAsync(tserver::TabletServerServiceProxy* proxy,
                   rpc::RpcController* controller,
                   rpc::ResponseCallback callback) override {
    Traits::InvokeAsync(proxy, &req_, &resp_, controller, std::move(callback));
  }

  typename Traits::Request req_;
  typename Traits::Response resp_;
  typename Traits::Callback callback_;
};

template <class Req>
void PrepareRequest(Req& req, rpc::RpcController& controller) {}

void PrepareRequest(tserver::UpdateTransactionRequestPB& req, rpc::RpcController& controller) {
  if (req.state().status() == TransactionStatus::CREATED) {
    auto id = TransactionId::GenerateRandom();
    req.mutable_state()->set_transaction_id(id.data(), id.size());
  }
}

void PrepareRequest(tserver::GetTransactionStatusRequestPB& req, rpc::RpcController& controller) {
  controller.set_invoke_callback_mode(rpc::InvokeCallbackMode::kThreadPoolHigh);
}

#define TRANSACTION_RPC_TRAITS_NAME(entry) BOOST_PP_CAT(TRANSACTION_RPC_NAME(entry), Traits)

#define TRANSACTION_RPC_TRAITS_CALL_CALLBACK_HELPER_WITHOUT_REQUEST() \
    callback(status, response)
#define TRANSACTION_RPC_TRAITS_CALL_CALLBACK_HELPER_WITH_REQUEST() \
    callback(status, request, response)

#define TRANSACTION_RPC_TRAITS_CALL_CALLBACK(entry) \
  BOOST_PP_CAT(TRANSACTION_RPC_TRAITS_CALL_CALLBACK_HELPER_, BOOST_PP_TUPLE_ELEM(2, 1, entry))()

#define TRANSACTION_RPC_TRAITS(i, data, entry) \
struct TRANSACTION_RPC_TRAITS_NAME(entry) { \
  static constexpr const char* kName = BOOST_PP_STRINGIZE(TRANSACTION_RPC_NAME(entry)); \
  typedef TRANSACTION_RPC_REQUEST_PB(entry) Request; \
  typedef TRANSACTION_RPC_RESPONSE_PB(entry) Response; \
  typedef TRANSACTION_RPC_CALLBACK(entry) Callback; \
  \
  static void CallCallback( \
      const Callback& callback, const Status& status, const Request& request, \
      const Response& response) { \
    TRANSACTION_RPC_TRAITS_CALL_CALLBACK(entry); \
  } \
  \
  static void InvokeAsync(tserver::TabletServerServiceProxy* proxy, \
                          Request* request, \
                          Response* response, \
                          rpc::RpcController* controller, \
                          rpc::ResponseCallback callback) { \
    PrepareRequest(*request, *controller); \
    proxy->BOOST_PP_CAT(TRANSACTION_RPC_NAME(entry), Async)( \
        *request, response, controller, std::move(callback)); \
  } \
}; \
\
constexpr const char* TRANSACTION_RPC_TRAITS_NAME(entry)::kName;

BOOST_PP_SEQ_FOR_EACH(TRANSACTION_RPC_TRAITS, ~, TRANSACTION_RPCS)

} // namespace

#define TRANSACTION_RPC_BODY(entry) { \
  return std::make_shared<TransactionRpc<TRANSACTION_RPC_TRAITS_NAME(entry)>>( \
      deadline, tablet, client, req, std::move(callback)); \
  }

BOOST_PP_SEQ_FOR_EACH(TRANSACTION_RPC_FUNCTION, TRANSACTION_RPC_BODY, TRANSACTION_RPCS)

} // namespace client
} // namespace yb
