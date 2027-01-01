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

#pragma once

#include <chrono>
#include <functional>
#include <unordered_map>

#include <boost/functional/hash.hpp>
#include <boost/container/small_vector.hpp>

#include "yb/gutil/ref_counted.h"

#include "yb/util/enums.h"
#include "yb/util/math_util.h"
#include "yb/util/slice.h"
#include "yb/util/strongly_typed_bool.h"

namespace yb {

class RefCntBuffer;
class RefCntSlice;
class Slice;
class Strand;
class StrandTask;
class ThreadPoolTask;
class YBThreadPool;
class YBTaggedThreadPools;

namespace rpc {

class Acceptor;
class AcceptorPool;
class AnyMessageConstPtr;
class AnyMessagePtr;
class CallResponse;
class CallStateListener;
class CallStateListenerFactory;
class ConnectionContext;
class DelayedTask;
class DumpRunningRpcsRequestPB;
class DumpRunningRpcsResponsePB;
class GrowableBufferAllocator;
class LightweightMessage;
class LocalYBInboundCall;
class MessengerBuilder;
class MetadataSerializer;
class MetadataSerializerFactory;
class PeriodicTimer;
class Poller;
class Protocol;
class Proxy;
class ProxyBase;
class ProxyCache;
class ProxyContext;
class ProxySource;
class Reactor;
class ReactorMonitor;
class ReactorTask;
class ReceivedSidecars;
class RefinedStream;
class RemoteMethod;
class RequestHeader;
class ResponseHeader;
class RpcCallParams;
class RpcConnectionPB;
class RpcContext;
class RpcController;
class Rpcs;
class Scheduler;
class SecureContext;
class ServicePoolImpl;
class Sidecars;
class Stream;
class StreamReadBuffer;

struct CallData;
struct OutboundCallMetrics;
struct OutboundMethodMetrics;
struct ProcessCallsResult;
struct ReactorMetrics;
struct RpcMethodMetrics;
struct RpcMetrics;

class RpcService;
using RpcServicePtr = scoped_refptr<RpcService>;
using RpcEndpointMap = std::unordered_map<
    Slice, std::pair<RpcServicePtr, size_t>, boost::hash<Slice>>;

class RpcCommand;
using RpcCommandPtr = std::shared_ptr<RpcCommand>;

class Connection;
class ConnectionContext;
using ConnectionPtr = std::shared_ptr<Connection>;
using ConnectionWeakPtr = std::weak_ptr<Connection>;

class InboundCall;
using InboundCallPtr = std::shared_ptr<InboundCall>;
using InboundCallWeakPtr = std::weak_ptr<InboundCall>;

using LocalYBInboundCallPtr = std::shared_ptr<LocalYBInboundCall>;
using LocalYBInboundCallWeakPtr = std::weak_ptr<LocalYBInboundCall>;

class Messenger;

class OutboundCall;
using OutboundCallPtr = std::shared_ptr<OutboundCall>;
using OutboundCallWeakPtr = std::weak_ptr<OutboundCall>;

class OutboundData;
using OutboundDataPtr = std::shared_ptr<OutboundData>;

class ServerEventList;
using ServerEventListPtr = std::shared_ptr<ServerEventList>;

class ServiceIf;
using ServiceIfPtr = std::shared_ptr<ServiceIf>;

using Strand = yb::Strand;
using StrandTask = yb::StrandTask;
using TaggedThreadPools = YBTaggedThreadPools;
using ThreadPool = YBThreadPool;
using ThreadPoolPtr = std::shared_ptr<ThreadPool>;
using ThreadPoolTag = uint64_t;
using ThreadPoolTask = yb::ThreadPoolTask;

using Publisher = std::function<int(const std::string&, const std::string&)>;

using ConnectionFilter = std::function<bool(const ConnectionPtr&)>;

// SteadyTimePoint is something like MonoTime, but 3rd party libraries know it and don't know about
// our private MonoTime.
using SteadyTimePoint = std::chrono::steady_clock::time_point;

class ConnectionContextFactory;
using ConnectionContextFactoryPtr = std::shared_ptr<ConnectionContextFactory>;

class StreamFactory;
using StreamFactoryPtr = std::shared_ptr<StreamFactory>;

YB_STRONGLY_TYPED_BOOL(ReadBufferFull);
YB_STRONGLY_TYPED_BOOL(Queue);

using ScheduledTaskId = int64_t;
constexpr ScheduledTaskId kInvalidTaskId = -1;

using ProxyPtr = std::shared_ptr<Proxy>;
using ResponseCallback = std::function<void()>;

YB_DEFINE_ENUM(ServicePriority, (kNormal)(kHigh));

// Specifies how to run callback for async outbound call.
YB_DEFINE_ENUM(InvokeCallbackMode,
    // On reactor thread.
    (kReactorThread)
    // On thread pool.
    (kThreadPoolNormal)
    (kThreadPoolHigh));

// Specifies where to run the handler of a local call.
YB_DEFINE_ENUM(LocalCallThreadMode,
    // On the service's thread pool.
    (kThreadPool)
    // In the current thread, if it belongs to the service's thread pool. Otherwise as kThreadPool.
    (kCurrentThread)
    // In DeferredLocalCall of the current thread, if it takes the call. Otherwise as kThreadPool.
    (kDeferred));

using SidecarHolder = std::pair<RefCntBuffer, Slice>;
using CallResponsePtr = std::shared_ptr<CallResponse>;
using RpcCallParamsPtr = std::shared_ptr<RpcCallParams>;
using ByteBlocks = boost::container::small_vector_base<RefCntSlice>;

} // namespace rpc
} // namespace yb
