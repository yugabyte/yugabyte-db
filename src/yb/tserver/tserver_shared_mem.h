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
#include <functional>
#include <memory>
#include <optional>
#include <string_view>

#include <boost/asio/ip/tcp.hpp>
#include <boost/interprocess/ipc/message_queue.hpp>

#include "yb/docdb/object_lock_shared_fwd.h"

#include "yb/gutil/strings/escaping.h"

#include "yb/tserver/tserver_util_fwd.h"

#include "yb/util/atomic.h"
#include "yb/util/concurrent_value.h"
#include "yb/util/logging.h"
#include "yb/util/monotime.h"
#include "yb/util/net/net_fwd.h"
#include "yb/util/shmem/annotations.h"
#include "yb/util/shmem/reserved_address_segment.h"
#include "yb/util/shmem/robust_lent_object.h"
#include "yb/util/shmem/shared_mem_allocator.h"
#include "yb/util/slice.h"
#include "yb/util/status_fwd.h"
#include "yb/util/strongly_typed_bool.h"
#include "yb/util/thread.h"
#include "yb/util/threadpool.h"
#include "yb/util/uuid.h"

#include "yb/yql/pggate/ybc_pg_typedefs.h"

namespace yb {

class ThreadPool;

}

namespace yb::tserver {

class TServerSharedData {
 public:
  static constexpr uint32_t kMaxNumDbCatalogVersions = kYBCMaxNumDbCatalogVersions;

  TServerSharedData();

  ~TServerSharedData();

  // This object is initialized early on, but until address negotiation with postmaster finishes,
  // it is mapped at a temporary address, and pointers in shared memory cannot be used. This is
  // called on tserver when negotiation is finished, and sets up the fields that require pointer
  // support.
  Status AllocatorsInitialized(SharedMemoryBackingAllocator& allocator);

  Status WaitAllocatorsInitialized();

  void SetHostEndpoint(const Endpoint& value, const std::string& host) {
    endpoint_ = value;
    strncpy(host_, host.c_str(), sizeof(host_) - 1);
    host_[sizeof(host_) - 1] = 0;
  }

  const Endpoint& endpoint() const {
    return endpoint_;
  }

  Slice host() const {
    return host_;
  }

  void SetYsqlCatalogVersion(uint64_t version) {
    catalog_version_.store(version, std::memory_order_release);
  }

  uint64_t ysql_catalog_version() const {
    return catalog_version_.load(std::memory_order_acquire);
  }

  void SetYsqlDbCatalogVersion(size_t index, uint64_t version) {
    DCHECK_LT(index, kMaxNumDbCatalogVersions);
    db_catalog_versions_[index].store(version, std::memory_order_release);
  }

  uint64_t ysql_db_catalog_version(size_t index) const {
    DCHECK_LT(index, kMaxNumDbCatalogVersions);
    return db_catalog_versions_[index].load(std::memory_order_acquire);
  }

  // The newest catalog version this node has a whole connection start's prefetch cached for, per
  // database. A backend starting up can read the catalog at this version from the local response
  // cache instead of fetching a fresh copy from the master leader, and applies the invalidation
  // messages between that version and the current one before it finishes starting up. Written only
  // when the last request of such a prefetch is cached, so it describes a set that is wholly here
  // rather than what some backend believes it fetched.
  void SetYsqlDbLastPrefetchedCatalogVersion(size_t index, uint64_t version) {
    DCHECK_LT(index, kMaxNumDbCatalogVersions);
    db_last_prefetched_catalog_versions_[index].store(version, std::memory_order_release);
  }

  uint64_t ysql_db_last_prefetched_catalog_version(size_t index) const {
    DCHECK_LT(index, kMaxNumDbCatalogVersions);
    return db_last_prefetched_catalog_versions_[index].load(std::memory_order_acquire);
  }

  // Last known catalog prefetch load on the master leader, refreshed from the heartbeat. Read by
  // postgres backends before they bump the catalog version, which is what sends the whole cluster
  // to the leader to prefetch again.
  void SetYsqlCatalogPrefetchLoad(uint32_t load) {
    ysql_catalog_prefetch_load_.store(load, std::memory_order_release);
  }

  uint32_t ysql_catalog_prefetch_load() const {
    return ysql_catalog_prefetch_load_.load(std::memory_order_acquire);
  }

  void SetPostgresAuthKey(uint64_t auth_key) {
    postgres_auth_key_ = auth_key;
  }

  uint64_t postgres_auth_key() const {
    return postgres_auth_key_;
  }

  void SetTserverUuid(const std::string& tserver_uuid) {
    DCHECK_EQ(tserver_uuid.size(), 32);
    a2b_hex(tserver_uuid.c_str(), tserver_uuid_, 16);
  }

  const unsigned char* tserver_uuid() const {
    return tserver_uuid_;
  }

  void SetCronLeaseEnd(MonoTime lease_end) {
    cron_lease_end_ = lease_end;
  }

  void SetCronCanStartJobs(bool can_start) {
    cron_can_start_jobs_ = can_start;
  }

  // Whether this node holds a valid (unexpired) pg_cron leader lease. Remains true while draining
  // after a step down, until the lease expires.
  bool HasCronLease() const;

  // Whether this node is the active pg_cron leader (holds a valid lease and has not stepped down).
  // Only the active leader starts new job runs.
  bool CanCronStartJobs() const;

  void SetPid(pid_t pid) {
    pid_ = pid;
  }

  pid_t pid() const {
    return pid_;
  }

 private:
  // Endpoint that should be used by local processes to access this tserver.
  Endpoint endpoint_;
  char host_[255 + 1]; // DNS name max length is 255, but on linux HOST_NAME_MAX is 64.

  std::atomic<uint64_t> catalog_version_{0};
  uint64_t postgres_auth_key_;
  unsigned char tserver_uuid_[16]; // Tserver UUID is stored as raw bytes.

  std::atomic<uint64_t> db_catalog_versions_[kMaxNumDbCatalogVersions] = {0};

  std::atomic<MonoTime> cron_lease_end_{MonoTime::kUninitialized};

  // Set while this node is the pg_cron leader, cleared when it steps down. CanCronStartJobs()
  // requires this flag and an unexpired lease: only then may the node start new job runs.
  std::atomic<bool> cron_can_start_jobs_{false};

  // pid of the local TServer
  pid_t pid_;

  // Whether AllocatorsInitialized() has been called -- until then, pointers in shared memory cannot
  // be used.
  std::atomic<bool> fully_initialized_{false};

  std::atomic<uint32_t> ysql_catalog_prefetch_load_{0};

  std::atomic<uint64_t> db_last_prefetched_catalog_versions_[kMaxNumDbCatalogVersions] = {0};
};

using SharedMemoryReadyCallback = std::function<void()>;

class SharedMemoryManager {
 public:
  ~SharedMemoryManager();

  Status InitializeTServer(std::string_view uuid);
  Status PrepareNegotiationTServer();
  Status SkipNegotiation();

  Status InitializePostmaster(int fd);
  Status InitializePgBackend(std::string_view uuid);

  Status ShutdownNegotiator();

  int NegotiationFd() const;

  bool IsReady() const {
    return ready_;
  }

  void SetReadyCallback(SharedMemoryReadyCallback&& callback);

  auto SharedData() {
    return data_.get();
  }

  SharedMemoryBackingAllocator& allocator() {
    return allocator_;
  }

 private:
  void ExecuteParentNegotiator(const std::shared_ptr<AddressSegmentNegotiator>& negotiator);

  Status PrepareAllocators(std::string_view uuid);
  Status InitializeParentAllocatorsAndObjects();
  Status InitializeChildAllocatorsAndObjects(std::string_view uuid);

  void SetReady();

  ReservedAddressSegment address_segment_;
  SharedMemoryBackingAllocator allocator_;

  ThreadPtr parent_negotiator_thread_;
  std::weak_ptr<AddressSegmentNegotiator> parent_negotiator_;
  bool is_parent_ = false;

  mutable std::mutex mutex_;
  SharedMemoryReadyCallback ready_callback_ GUARDED_BY(mutex_);

  std::atomic<bool> ready_{false};
  SharedMemoryAllocatorPrepareState prepare_state_;
  ConcurrentPointer<TServerSharedData> data_{nullptr};
};

using PgSessionObjectLockData = RobustLentObject<docdb::ObjectLockSharedState>;

YB_STRONGLY_TYPED_BOOL(Create);

// Wakes one PG session worker (see pg_session_worker.h) on behalf of many sessions. Lives in its
// own shared memory segment. A backend rings the slot of its session after it has put a request
// into the session's exchange, so the worker does not need a waiting thread for each session.
class PgSessionDoorbellHolder {
 public:
  static constexpr size_t kNumSlots = 4096;

  // The tserver creates the segment, backends open it.
  static Result<PgSessionDoorbellHolder> Make(
      const std::string& instance_id, size_t worker_index, Create create);

  PgSessionDoorbellHolder(PgSessionDoorbellHolder&&);
  PgSessionDoorbellHolder& operator=(PgSessionDoorbellHolder&&);
  ~PgSessionDoorbellHolder();

  // Wakes the worker to look at the exchange of the slot.
  Status Ring(size_t slot);
  // Wakes the worker without a slot.
  Status Wake();
  // Waits for Ring or Wake. Returns at the deadline at the latest, could return earlier.
  void Wait(CoarseTimePoint deadline);
  // Calls the functor for each rung slot. Returns whether there was any.
  bool TakeRung(const std::function<void(size_t)>& functor);

 private:
  class Impl;
  explicit PgSessionDoorbellHolder(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;
};

// Identifies the doorbell that a session should ring.
struct PgSessionDoorbellId {
  size_t worker_index;
  size_t slot;
};

class SharedExchangeHeader;

class SharedExchange {
 public:
  SharedExchange(SharedExchangeHeader& header, size_t exchange_size);

  // Requests ring this doorbell instead of posting the semaphore of the exchange.
  void SetDoorbell(PgSessionDoorbellHolder&& doorbell, size_t slot);

  std::byte* Obtain(size_t required_size);
  Status SendRequest();
  Result<Slice> FetchResponse(CoarseTimePoint deadline);
  bool ResponseReady();
  bool ReadyToSend();
  bool busy() const;
  void ResetBusy();
  void Respond(size_t size);
  Result<size_t> Poll();
  // Same as Poll, but does not wait: fails when there is no request.
  Result<size_t> TryPoll();
  void SignalStop();

 private:
  SharedExchangeHeader& header_;
  std::optional<PgSessionDoorbellHolder> doorbell_;
  size_t doorbell_slot_ = 0;
  size_t exchange_size_;
  size_t last_size_;
  bool failed_previous_request_ = false;
};

using SharedExchangeListener = std::function<void(size_t)>;

class SharedExchangeRunnable :
    public ThreadPoolTask, public std::enable_shared_from_this<SharedExchangeRunnable> {
 public:
  SharedExchangeRunnable(
      SharedExchange& exchange, uint64_t session_id, const SharedExchangeListener& listener);

  ~SharedExchangeRunnable();

  SharedExchange& exchange() {
    return exchange_;
  }

  bool ReadyToShutdown() const;

  Status Start(YBThreadPool& thread_pool);

  void StartShutdown();
  void CompleteShutdown();

 private:
  void Run() override;
  void Done(const Status& status) override;

  SharedExchange& exchange_;
  uint64_t session_id_;
  SharedExchangeListener listener_;
  std::promise<Status> stop_promise_;
  std::shared_future<Status> stop_future_;
};

struct SharedExchangeMessage {
  uint64_t session_id;
  size_t size;
};

class PgSessionSharedMemoryManager {
 public:
  PgSessionSharedMemoryManager();
  PgSessionSharedMemoryManager(PgSessionSharedMemoryManager&&);
  ~PgSessionSharedMemoryManager();

  PgSessionSharedMemoryManager& operator=(PgSessionSharedMemoryManager&&);

  const std::string& instance_id() const;
  uint64_t session_id() const;

  // Called by the tserver before the session id is sent to the backend, which then rings this
  // doorbell for each request.
  void UseDoorbell(const PgSessionDoorbellId& id);

  SharedExchange& exchange();

  [[nodiscard]] PgSessionObjectLockData& object_locking_data();

  void SetOldestReadPointSerialNo(uint64_t serial_no);
  // Returns a pointer into session shared memory; valid for the manager's lifetime.
  [[nodiscard]] std::atomic<uint64_t>* OldestReadPointSerialNoPtr();

  static Result<PgSessionSharedMemoryManager> Make(
      const std::string& instance_id, uint64_t session_id, Create create);

  static Status Cleanup(const std::string& instance_id);

 private:
  class Impl;

  explicit PgSessionSharedMemoryManager(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

constexpr size_t kTooBigResponseMark = 1ULL << 63;
constexpr size_t kBigSharedMemoryMarkShift = 62;
constexpr size_t kBigSharedMemoryMark = 1ULL << kBigSharedMemoryMarkShift;
constexpr size_t kBigSharedMemoryIdShift = 40;
constexpr size_t kBigSharedMemoryMaxId =
    (1ULL << (kBigSharedMemoryMarkShift - kBigSharedMemoryIdShift)) - 1;

std::string MakeSharedMemoryBigSegmentName(const std::string& instance_id, uint64_t id);

}  // namespace yb::tserver
