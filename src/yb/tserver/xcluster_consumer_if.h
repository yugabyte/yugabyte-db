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

#include <memory>
#include <optional>

#include "yb/cdc/cdc_consumer.pb.h"
#include "yb/client/client_fwd.h"
#include "yb/common/common_fwd.h"
#include "yb/common/entity_ids_types.h"
#include "yb/util/metrics_fwd.h"
#include "yb/util/result.h"

namespace yb {

struct CdcTableStats;
class JsonWriter;
struct XClusterPollerStats;

namespace cdc {
class ConsumerRegistryPB;
}  // namespace cdc

namespace pgwrapper {
class PGConn;
}  // namespace pgwrapper

namespace master {
class TSHeartbeatRequestPB;
}  // namespace master

namespace rpc {
class ProxyCache;
}  // namespace rpc

namespace tserver {

class TabletServer;
class TserverXClusterContextIf;
class XClusterPoller;

class XClusterConsumerIf {
 public:
  virtual ~XClusterConsumerIf() = default;

  virtual void Shutdown() = 0;

  virtual void HandleMasterHeartbeatResponse(
      const cdc::ConsumerRegistryPB* consumer_registry, int32_t cluster_config_version) = 0;
  virtual SchemaVersion GetMinXClusterSchemaVersion(
      const TableId& table_id, const ColocationId& colocation_id) = 0;
  virtual int32_t cluster_config_version() const = 0;

  // Replaces the set of tablets that are polled into CDC tables.
  virtual void HandleCdcTableRegistry(const cdc::CdcTablePollerRegistryPB& registry) = 0;
  // Version of the last registry applied by HandleCdcTableRegistry. 0 if none.
  virtual uint64_t cdc_table_registry_version() const = 0;
  // To be called after HandleCdcTableRegistry for the same heartbeat response.
  virtual void HandleCdcTableCatalogSafeTimes(
      const cdc::CdcTableCatalogSafeTimesPB& safe_times) = 0;
  // Adds a report for each CDC table poller whose tablet has been split.
  virtual void FillCdcTableSplitReports(
      google::protobuf::RepeatedPtrField<cdc::CdcTableSplitReportPB>* reports) = 0;
  // The safe times of the CDC table pollers, for the master to compute the CDC safe times from.
  virtual void FillCdcTableSafeTimeReport(cdc::CdcTableSafeTimeReportPB* report) = 0;
  // From the heartbeat response to the last report: the cover_seqno whose tablets the master holds.
  virtual void HandleCdcTableSafeTimeAck(std::optional<uint64_t> acked_cover_seqno) = 0;

  virtual Status ReloadCertificates() = 0;
  virtual void PopulateMasterHeartbeatRequest(
      master::TSHeartbeatRequestPB* req, bool needs_full_tablet_report) = 0;
  virtual std::vector<XClusterPollerStats> GetPollerStats() const = 0;
  // The streams of the last CDC table registry, each with the statistics of its pollers that this
  // tserver runs.
  virtual CdcTableStats GetCdcTableStats() const = 0;

  virtual std::vector<TabletId> TEST_producer_tablets_running() const = 0;
  virtual uint32_t TEST_GetNumSuccessfulWriteRpcs() = 0;
  virtual std::vector<std::shared_ptr<XClusterPoller>> TEST_ListPollers() const = 0;
  virtual void WriteServerMetaCacheAsJson(JsonWriter& writer) const = 0;
  virtual void ClearAllClientMetaCaches() const = 0;
  virtual scoped_refptr<Counter> TEST_metric_replication_error_count() const = 0;
  virtual scoped_refptr<Counter> TEST_metric_apply_failure_count() const = 0;
  virtual scoped_refptr<Counter> TEST_metric_poll_failure_count() const = 0;
};

typedef std::function<Result<pgwrapper::PGConn>(const std::string&, const CoarseTimePoint&)>
    ConnectToPostgresFunc;
typedef std::function<Result<std::pair<NamespaceId, NamespaceName>>(const TabletId&)>
    GetNamespaceInfoFunc;

Result<std::unique_ptr<XClusterConsumerIf>> CreateXClusterConsumer(
    std::function<int64_t(const TabletId&)> get_leader_term, const std::string& ts_uuid,
    client::YBClient& local_client, ConnectToPostgresFunc connect_to_pg_func,
    GetNamespaceInfoFunc get_namespace_info_func, TserverXClusterContextIf& xcluster_context,
    const scoped_refptr<MetricEntity>& server_metric_entity);

}  // namespace tserver
}  // namespace yb
