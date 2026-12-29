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

#include <functional>
#include <string>

#include "yb/ash/ash_fwd.h"
#include "yb/cdc/cdc_types.h"
#include "yb/tserver/xcluster_async_executor.h"
#include "yb/tserver/xcluster_ddl_queue_handler.h"
#include "yb/tserver/xcluster_output_client.h"
#include "yb/common/hybrid_time.h"
#include "yb/tserver/xcluster_poller_id.h"
#include "yb/tserver/xcluster_poller_stats.h"
#include "yb/util/locks.h"
#include "yb/util/status_fwd.h"

#pragma once

namespace yb {

class ThreadPool;

namespace rpc {

class RpcController;

} // namespace rpc

namespace cdc {

class CDCServiceProxy;

} // namespace cdc

namespace client {
class XClusterRemoteClientHolder;
}  // namespace client

namespace tserver {

class AutoFlagsCompatibleVersion;
class XClusterConsumer;
class XClusterDDLQueueHandler;

class XClusterPoller : public XClusterAsyncExecutor {
 public:
  XClusterPoller(
      const xcluster::ProducerTabletInfo& producer_tablet_info,
      const xcluster::ConsumerTabletInfo& consumer_tablet_info,
      const NamespaceId& consumer_namespace_id,
      std::shared_ptr<const AutoFlagsCompatibleVersion> auto_flags_version, ThreadPool* thread_pool,
      rpc::Rpcs* rpcs, client::YBClient& local_client,
      const std::shared_ptr<client::XClusterRemoteClientHolder>& source_client,
      XClusterConsumer* xcluster_consumer, int64_t leader_term,
      std::function<int64_t(const TabletId&)> get_leader_term, bool is_automatic_mode,
      bool is_stream_paused, const std::string& ts_uuid);
  ~XClusterPoller();

  void Init(
      bool use_local_tserver, rocksdb::RateLimiter* rate_limiter, bool is_ddl_queue_client = false);
  void InitDDLQueuePoller(
      bool use_local_tserver, rocksdb::RateLimiter* rate_limiter,
      const NamespaceId& source_namespace_id, const NamespaceName& target_namespace_name,
      TserverXClusterContextIf& xcluster_context, ConnectToPostgresFunc connect_to_pg_func);

  void StartShutdown() override;
  void CompleteShutdown() override;

  bool ShouldContinuePolling() const;

  // Begins poll process for a producer tablet.
  void SchedulePoll();

  void UpdateSchemaVersions(const cdc::XClusterSchemaVersionMap& schema_versions)
      EXCLUDES(schema_version_lock_);

  void UpdateColocatedSchemaVersionMap(
      const cdc::ColocatedSchemaVersionMap& colocated_schema_version_map)
      EXCLUDES(schema_version_lock_);

  std::string LogPrefix() const override;
  const XClusterPollerId& GetPollerId() const { return poller_id_; }

  HybridTime GetSafeTime() const;

  const xcluster::ConsumerTabletInfo& GetConsumerTabletInfo() const {
    return consumer_tablet_info_;
  }
  const NamespaceId& GetConsumerNamespaceId() const { return consumer_namespace_id_; }
  const xcluster::ProducerTabletInfo& GetProducerTabletInfo() const {
    return producer_tablet_info_;
  }

  bool IsStuck() const;
  std::string State() const;

  XClusterPollerStats GetStats() const;

  uint32 TEST_apply_failures() const { return apply_failures_.load(std::memory_order_acquire); }

  int64_t GetLeaderTerm() const { return poller_id_.leader_term; }

  void MarkFailed(const std::string& reason, const Status& status = Status::OK()) override;
  // Stores a replication error and detail. This overwrites a previously stored 'error'.
  void StoreReplicationError(ReplicationErrorPb error, const std::string& error_detail = {})
      EXCLUDES(replication_error_mutex_);
  // Stores a generic SYSTEM_ERROR if the current error is OK or uninitialized. Does not overwrite
  // a more specific error that has already been set.
  void StoreNOKReplicationError() EXCLUDES(replication_error_mutex_);
  void StoreDdlQueueReplicationError(const Status& status) EXCLUDES(replication_error_mutex_);
  void ClearReplicationError() EXCLUDES(replication_error_mutex_);
  void TEST_IncrementNumSuccessfulWriteRpcs();
  void ApplyChangesCallback(XClusterOutputClientResponse&& response);

  void SetPaused(bool is_paused);

  bool IsShutdownComplete() const { return shutdown_completed_; }
  bool IsDdlQueuePoller() const { return ddl_queue_handler_ != nullptr; }

  // Whether this is a paused ddl_queue poller blocked inside a replicated DDL. Lock free.
  bool ShouldKillStuckDdlBackend() const;

  // Terminates the Postgres backend running that DDL. Blocks on a Postgres round trip, so must not
  // be called while holding locks.
  void KillStuckDdlBackend();

  const ash::WaitStateInfoPtr& wait_state() { return wait_state_; }

 private:
  const xcluster::ReplicationGroupId& GetReplicationGroupId() const {
    return producer_tablet_info_.replication_group_id;
  }

  bool IsOffline() override;

  void DoCompleteShutdown();

  // Marks a ddl_queue_handler_ call as in flight. CompleteShutdown does not wait for such a call;
  // this scope completes the shutdown itself when the call ends.
  //
  // Usage: wrap every handler call, whether or not it takes data_mutex_. When it does, create the
  // scope before ACQUIRE_MUTEX_IF_ONLINE_ELSE_RETURN.
  class DDLQueueHandlerCallScope {
   public:
    explicit DDLQueueHandlerCallScope(XClusterPoller& poller);
    ~DDLQueueHandlerCallScope();

   private:
    XClusterPoller& poller_;
  };

  void DoPoll() EXCLUDES(data_mutex_);

  Status DoPausePoller();
  void ScheduleApplyChanges(std::shared_ptr<cdc::GetChangesResponsePB> get_changes_response);
  void ApplyChanges(std::shared_ptr<cdc::GetChangesResponsePB> get_changes_response)
      EXCLUDES(data_mutex_);
  void VerifyApplyChangesResponse(XClusterOutputClientResponse response);
  void HandleApplyChangesResponse(XClusterOutputClientResponse response) EXCLUDES(data_mutex_);
  void InvalidateSafeTime();
  void UpdateSchemaVersionsForApply() EXCLUDES(schema_version_lock_);
  bool IsLeaderTermValid() REQUIRES(data_mutex_);

  void MarkReplicationPaused();

  Status InitializeWaitState(const std::string& ts_uuid);

  void IncrementPollFailures(const Status& status);

 protected:
  // The hooks below let a subclass poll a stream that is not an xCluster stream and apply its
  // changes differently. The implementations in this class are the xCluster ones. An override of a
  // hook that requires data_mutex_ must not block, because CompleteShutdown waits for data_mutex_,
  // and must not call anything that takes it. The xCluster ProcessGetChangesResponseError does
  // block: it reports a new AutoFlags config version to the master.

  // The client to send GetChanges with. Null only for an xCluster poller created for a paused
  // stream, which has no source client; DoPoll fails it once the stream is resumed.
  virtual client::YBClient* GetChangesClient();

  virtual Status PrepareGetChangesRequest(cdc::GetChangesRequestPB* req) REQUIRES(data_mutex_);

  // Sends the GetChanges request, or returns a function that sends it, which DoPoll then calls
  // with data_mutex_ released and req still in scope. Either way the response must reach
  // HandleGetChangesResponse on a thread that does not hold data_mutex_. CompleteShutdown neither
  // waits for the returned function nor aborts it, so it must not use the output client or anything
  // else that CompleteShutdown tears down.
  virtual std::function<void()> SendGetChangesRequest(
      client::YBClient* client, cdc::GetChangesRequestPB* req) REQUIRES(data_mutex_);

  void HandleGetChangesResponse(Status status, std::shared_ptr<cdc::GetChangesResponsePB> resp)
      EXCLUDES(data_mutex_);

  virtual Status ProcessGetChangesResponseError(const cdc::GetChangesResponsePB& resp)
      REQUIRES(data_mutex_);

  // Whether the response has nothing to apply, so that the poll ends as an apply of no records
  // would, without going through the output client.
  virtual bool CanSkipApply(const cdc::GetChangesResponsePB& resp) const REQUIRES(data_mutex_) {
    return false;
  }

  // Called once the changes of a GetChanges response have been applied, to record where the next
  // GetChanges request continues from.
  virtual void ChangesApplied(const XClusterOutputClientResponse& response) REQUIRES(data_mutex_);

  // Never lowers the safe time.
  void UpdateSafeTime(HybridTime new_time);

  // Reports a replication error to the consumer, which sends it to the master. Called by
  // StoreReplicationError only when the error or its detail has changed, with
  // replication_error_mutex_ held: an override must not call StoreReplicationError,
  // StoreNOKReplicationError or ClearReplicationError, which take it.
  virtual void ReportReplicationError(ReplicationErrorPb error, const std::string& error_detail)
      REQUIRES(replication_error_mutex_);

  // Count a failed apply and a failed poll in the consumer's xCluster metrics. The status is what
  // failed, and is OK for an apply that TEST_xcluster_simulate_random_failure_after_apply fails.
  virtual void CountApplyFailure(const Status& status);
  virtual void CountPollFailure(const Status& status);

  // What the poll statistics record of a response once it has been applied.
  struct ReceivedChanges {
    int num_records = 0;
    // WAL index that the response got to.
    int64_t index = 0;
    size_t bytes = 0;
  };
  virtual ReceivedChanges GetReceivedChanges(const XClusterOutputClientResponse& response) const;

  // The consumer is unsafe to use after shutdown.
  XClusterConsumer* xcluster_consumer() const { return xcluster_consumer_; }
  client::YBClient& local_client() const { return local_client_; }
  const std::shared_ptr<XClusterOutputClientIf>& output_client() const { return output_client_; }
  // For a subclass that does not call Init.
  void SetOutputClient(std::shared_ptr<XClusterOutputClientIf> output_client)
      REQUIRES(data_mutex_) {
    output_client_ = std::move(output_client);
  }

 private:
  const xcluster::ProducerTabletInfo producer_tablet_info_;
  const xcluster::ConsumerTabletInfo consumer_tablet_info_;
  const NamespaceId consumer_namespace_id_;
  const XClusterPollerId poller_id_;
  const std::shared_ptr<const AutoFlagsCompatibleVersion> auto_flags_version_;
  const bool is_automatic_mode_;

  mutable rw_spinlock schema_version_lock_;
  cdc::XClusterSchemaVersionMap schema_version_map_ GUARDED_BY(schema_version_lock_);
  cdc::ColocatedSchemaVersionMap colocated_schema_version_map_ GUARDED_BY(schema_version_lock_);

 protected:
  // Protected for the REQUIRES annotations of the hooks above.
  mutable std::mutex data_mutex_;

 private:
  std::atomic<bool> shutdown_ = false;
  std::atomic<bool> shutdown_completed_ = false;

  // Number of live DDLQueueHandlerCallScope objects.
  // Used in the shutdown path: CompleteShutdown does not wait while this is nonzero, and the last
  // scope to exit completes the shutdown instead.
  // Also used for IsStuck, which skips the stuck check while this is nonzero (since a handler could
  // be running a long DDL).
  //
  // Store last_task_schedule_time_ before changing this, and load this before
  // last_task_schedule_time_, so that IsStuck does not count a finished call's duration.
  std::atomic<int32_t> active_ddl_queue_handler_calls_ = 0;

  // In failed state we do not poll for changes and are awaiting shutdown.
  std::atomic<bool> is_failed_ = false;
  std::mutex shutdown_mutex_;
  std::condition_variable shutdown_cv_;

  OpIdPB op_id_ GUARDED_BY(data_mutex_);
  std::function<int64_t(const TabletId&)> get_leader_term_;

  client::YBClient& local_client_;
  std::shared_ptr<XClusterOutputClientIf> output_client_;
  std::shared_ptr<client::XClusterRemoteClientHolder> source_client_;
  std::shared_ptr<XClusterDDLQueueHandler> ddl_queue_handler_;

  // Unsafe to use after shutdown.
  XClusterConsumer* const xcluster_consumer_;

  std::atomic<HybridTime> producer_safe_time_;

  std::atomic<bool> is_stream_paused_;
  std::atomic<uint32> poll_failures_ = 0;
  std::atomic<uint32> apply_failures_ = 0;
  std::atomic<uint32> idle_polls_ = 0;

  bool processed_change_metadata_op_in_last_poll_ = false;
  bool TEST_has_polled_ = false;

  // Replication errors that are tracked and reported to the master.
  std::mutex replication_error_mutex_;
  ReplicationErrorPb previous_replication_error_ GUARDED_BY(replication_error_mutex_) =
      ReplicationErrorPb::REPLICATION_ERROR_UNINITIALIZED;
  std::string previous_replication_error_detail_ GUARDED_BY(replication_error_mutex_);

  PollStatsHistory poll_stats_history_;

  ash::WaitStateInfoPtr wait_state_;
};

} // namespace tserver
} // namespace yb
