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
//
#include "yb/cdc/xrepl_metrics.h"

#include "yb/util/metrics.h"
#include "yb/util/trace.h"


// Metrics of a (stream, tablet) computed from its GetChanges calls. Each is defined twice: for
// an xCluster stream, and with a cdc_ prefix for the internal stream of a CDC table. One macro
// defines both, so that the two can't drift apart.
// Todo(Rahul): Figure out appropriate aggregation functions for these metrics.
#define GET_CHANGES_METRIC_DEFINE_gauge(type, name, label, unit, desc) \
  METRIC_DEFINE_gauge_##type(xcluster, name, "xCluster " label, unit, desc, \
      {0 /* zero means we don't expose it as counter */, yb::AggregationFunction::kMax}); \
  METRIC_DEFINE_gauge_##type(cdc_table_stream, cdc_##name, "CDC Table " label, unit, desc, \
      {0 /* zero means we don't expose it as counter */, yb::AggregationFunction::kMax})

METRIC_DEFINE_event_stats(xcluster, rpc_payload_bytes_responded, "xCluster Bytes Responded",
    yb::MetricUnit::kBytes,
    "Payload size of responses to GetChanges requests (only when records are included)");
METRIC_DEFINE_event_stats(cdc_table_stream, cdc_rpc_payload_bytes_responded,
    "CDC Table Bytes Responded",
    yb::MetricUnit::kBytes,
    "Payload size of responses to GetChanges requests (only when records are included)");

METRIC_DEFINE_counter(xcluster, rpc_heartbeats_responded, "xCluster Rpc Heartbeat Count",
    yb::MetricUnit::kRequests,
    "Number of responses to GetChanges requests without a record payload.");
METRIC_DEFINE_counter(cdc_table_stream, cdc_rpc_heartbeats_responded,
    "CDC Table Rpc Heartbeat Count",
    yb::MetricUnit::kRequests,
    "Number of responses to GetChanges requests without a record payload.");

GET_CHANGES_METRIC_DEFINE_gauge(int64, last_read_opid_term, "Last Read OpId (Term)",
    yb::MetricUnit::kOperations,
    "ID of the Last Read Producer Operation from a GetChanges request. Format = term.index");

GET_CHANGES_METRIC_DEFINE_gauge(int64, last_read_opid_index, "Last Read OpId (Index)",
    yb::MetricUnit::kOperations,
    "ID of the Last Read Producer Operation from a GetChanges request. Format = term.index");

GET_CHANGES_METRIC_DEFINE_gauge(int64, last_checkpoint_opid_index, "Last Checkpoint OpId (Index)",
    yb::MetricUnit::kOperations,
    "ID of the Last Checkpoint Sent by Consumer in a GetChanges request. Format = term.index");

GET_CHANGES_METRIC_DEFINE_gauge(uint64, last_read_hybridtime, "Last Read HybridTime.",
    yb::MetricUnit::kMicroseconds,
    "HybridTime of the Last Read Operation from a GetChanges request");

GET_CHANGES_METRIC_DEFINE_gauge(uint64, last_read_physicaltime, "Last Read Physical TIme.",
    yb::MetricUnit::kMicroseconds,
    "Physical Time of the Last Read Operation from a GetChanges request");

GET_CHANGES_METRIC_DEFINE_gauge(uint64, last_checkpoint_physicaltime,
    "Last Committed Physical Time.",
    yb::MetricUnit::kMicroseconds,
    "Physical Time of the Last Committed Operation on Consumer.");

GET_CHANGES_METRIC_DEFINE_gauge(int64, last_readable_opid_index, "Last Readable OpId (Index)",
    yb::MetricUnit::kOperations,
    "Index of the Last Producer Operation that a GetChanges request COULD read.");

GET_CHANGES_METRIC_DEFINE_gauge(int64, async_replication_sent_lag_micros,
    "Physical Time Lag Last Sent",
    yb::MetricUnit::kMicroseconds,
    "Lag between commit time of last record polled and last record applied on producer.");

GET_CHANGES_METRIC_DEFINE_gauge(int64, async_replication_committed_lag_micros,
    "Physical Time Lag Last Committed",
    yb::MetricUnit::kMicroseconds, "Lag between last record applied on consumer and producer.");

GET_CHANGES_METRIC_DEFINE_gauge(uint64, last_getchanges_time, "Last GetChanges Physical Time",
    yb::MetricUnit::kMicroseconds,
    "Physical time of the last GetChanges request received from the consumer.");

GET_CHANGES_METRIC_DEFINE_gauge(int64, time_since_last_getchanges,
    "Physical Time Last GetChanges",
    yb::MetricUnit::kMicroseconds,
    "Physical time ellapsed since the last GetChanges request received from the consumer.");

GET_CHANGES_METRIC_DEFINE_gauge(uint64, last_caughtup_physicaltime,
    "Last Caught-up Physical Time.",
    yb::MetricUnit::kMicroseconds,
    "Physical Time till which consumer has caught-up with producer.");

#undef GET_CHANGES_METRIC_DEFINE_gauge

// xCluster only.
METRIC_DEFINE_gauge_bool(xcluster, is_bootstrap_required, "Is Bootstrap Required",
    yb::MetricUnit::kUnits,
    "Is bootstrap required for the replication universe.",
    {0 /* zero means we don't expose it as counter */, yb::AggregationFunction::kMax});

// CDC table only: where a GetChanges call on an internal stream spends its time.
METRIC_DEFINE_event_stats(cdc_table_stream, cdc_wal_read_time, "CDC Table WAL Read Time",
    yb::MetricUnit::kMicroseconds,
    "Time a GetChanges call on the internal stream of a CDC table spent reading the WAL.");

METRIC_DEFINE_event_stats(cdc_table_stream, cdc_intent_read_time, "CDC Table Intent Read Time",
    yb::MetricUnit::kMicroseconds,
    "Time a GetChanges call on the internal stream of a CDC table spent reading intents.");

METRIC_DEFINE_event_stats(cdc_table_stream, cdc_getchanges_total_processing_latency,
    "CDC Table GetChanges Processing Latency",
    yb::MetricUnit::kMicroseconds,
    "Time taken to serve a GetChanges call on the internal stream of a CDC table.");

// CdcSdk Tablet metrics.
METRIC_DEFINE_gauge_int64(cdcsdk, cdcsdk_sent_lag_micros, "CDCSDK sent Lag",
    yb::MetricUnit::kMicroseconds,
    "Lag between last committed record in the producer and the last sent record.",
    {0 /* zero means we don't expose it as counter */, yb::AggregationFunction::kMax});

METRIC_DEFINE_counter(cdcsdk, cdcsdk_traffic_sent, "CDCSDK total traffic sent in bytes.",
    yb::MetricUnit::kBytes,
    "Total traffic sent in bytes.");

METRIC_DEFINE_counter(cdcsdk, cdcsdk_change_event_count, "Total number of change events sent.",
    yb::MetricUnit::kUnits, "Total number of change events sent.");

METRIC_DEFINE_gauge_uint64(cdcsdk, cdcsdk_expiry_time_ms, "CDCSDK stream expiry time.",
    yb::MetricUnit::kMilliseconds,
    "CDCSDK stream expiry time in milliseconds.",
    {0 /* zero means we don't expose it as counter */, yb::AggregationFunction::kMax});

METRIC_DEFINE_gauge_uint64(cdcsdk, cdcsdk_last_sent_physicaltime, "CDCSDK Last Read Physical Time.",
    yb::MetricUnit::kMicroseconds,
    "Physical Time of the Last Read Operation from a CDCSDK GetChanges request",
    {0 /* zero means we don't expose it as counter */, yb::AggregationFunction::kMax});

METRIC_DEFINE_gauge_uint64(cdcsdk, cdcsdk_flush_lag, "CDCSDK flush Lag",
    yb::MetricUnit::kMicroseconds,
    "Lag between last committed record in the WAL and the replication slot's restart time.",
    {0 /* zero means we don't expose it as counter */, yb::AggregationFunction::kMax});

// CDC Server Metrics
METRIC_DEFINE_counter(server, cdc_rpc_proxy_count, "CDC Rpc Proxy Count", yb::MetricUnit::kRequests,
  "Number of CDC GetChanges requests that required proxy forwarding");

METRIC_DEFINE_counter(server, cdc_table_rpc_proxy_count, "CDC Table Rpc Proxy Count",
  yb::MetricUnit::kRequests,
  "Number of GetChanges requests on the internal stream of a CDC table that required proxy "
  "forwarding");

namespace yb {
namespace xrepl {

struct GetChangesTabletMetrics::Prototypes {
  const EventStatsPrototype& rpc_payload_bytes_responded;
  const CounterPrototype& rpc_heartbeats_responded;
  const GaugePrototype<int64_t>& last_read_opid_term;
  const GaugePrototype<int64_t>& last_read_opid_index;
  const GaugePrototype<int64_t>& last_checkpoint_opid_index;
  const GaugePrototype<uint64_t>& last_read_hybridtime;
  const GaugePrototype<uint64_t>& last_read_physicaltime;
  const GaugePrototype<uint64_t>& last_checkpoint_physicaltime;
  const GaugePrototype<int64_t>& last_readable_opid_index;
  const GaugePrototype<int64_t>& async_replication_sent_lag_micros;
  const GaugePrototype<int64_t>& async_replication_committed_lag_micros;
  const GaugePrototype<uint64_t>& last_getchanges_time;
  const GaugePrototype<int64_t>& time_since_last_getchanges;
  const GaugePrototype<uint64_t>& last_caughtup_physicaltime;
};

// The prototypes of the GetChangesTabletMetrics members, named with the given prefix.
#define GET_CHANGES_METRIC_PROTOTYPES(prefix) \
  { \
    .rpc_payload_bytes_responded = METRIC_##prefix##rpc_payload_bytes_responded, \
    .rpc_heartbeats_responded = METRIC_##prefix##rpc_heartbeats_responded, \
    .last_read_opid_term = METRIC_##prefix##last_read_opid_term, \
    .last_read_opid_index = METRIC_##prefix##last_read_opid_index, \
    .last_checkpoint_opid_index = METRIC_##prefix##last_checkpoint_opid_index, \
    .last_read_hybridtime = METRIC_##prefix##last_read_hybridtime, \
    .last_read_physicaltime = METRIC_##prefix##last_read_physicaltime, \
    .last_checkpoint_physicaltime = METRIC_##prefix##last_checkpoint_physicaltime, \
    .last_readable_opid_index = METRIC_##prefix##last_readable_opid_index, \
    .async_replication_sent_lag_micros = METRIC_##prefix##async_replication_sent_lag_micros, \
    .async_replication_committed_lag_micros = \
        METRIC_##prefix##async_replication_committed_lag_micros, \
    .last_getchanges_time = METRIC_##prefix##last_getchanges_time, \
    .time_since_last_getchanges = METRIC_##prefix##time_since_last_getchanges, \
    .last_caughtup_physicaltime = METRIC_##prefix##last_caughtup_physicaltime, \
  }

#define PINIT(x) x(prototypes.x.Instantiate(entity))
#define PGINIT(x) x(prototypes.x.Instantiate(entity, 0))
GetChangesTabletMetrics::GetChangesTabletMetrics(
    const scoped_refptr<MetricEntity>& entity, const Prototypes& prototypes)
    : PINIT(rpc_payload_bytes_responded),
      PINIT(rpc_heartbeats_responded),
      PGINIT(last_read_opid_term),
      PGINIT(last_read_opid_index),
      PGINIT(last_checkpoint_opid_index),
      PGINIT(last_read_hybridtime),
      PGINIT(last_read_physicaltime),
      PGINIT(last_checkpoint_physicaltime),
      PGINIT(last_readable_opid_index),
      PGINIT(async_replication_sent_lag_micros),
      PGINIT(async_replication_committed_lag_micros),
      PGINIT(last_getchanges_time),
      PGINIT(time_since_last_getchanges),
      PGINIT(last_caughtup_physicaltime),
      entity_(entity) {}
#undef PINIT
#undef PGINIT

void GetChangesTabletMetrics::ClearMetrics() {
  last_read_opid_term->set_value(0);
  last_read_opid_index->set_value(0);
  last_checkpoint_opid_index->set_value(0);
  last_read_hybridtime->set_value(0);
  last_read_physicaltime->set_value(0);
  last_checkpoint_physicaltime->set_value(0);
  last_readable_opid_index->set_value(0);
  async_replication_sent_lag_micros->set_value(0);
  async_replication_committed_lag_micros->set_value(0);
  last_getchanges_time->set_value(0);
  time_since_last_getchanges->set_value(0);
  last_caughtup_physicaltime->set_value(0);
}

#define MINIT(x) x(METRIC_##x.Instantiate(entity))
#define GINIT(x) x(METRIC_##x.Instantiate(entity, 0))
XClusterTabletMetrics::XClusterTabletMetrics(const scoped_refptr<MetricEntity>& entity)
    : GetChangesTabletMetrics(entity, GET_CHANGES_METRIC_PROTOTYPES()),
      GINIT(is_bootstrap_required) {}

void XClusterTabletMetrics::ClearMetrics() {
  GetChangesTabletMetrics::ClearMetrics();
  is_bootstrap_required->set_value(false);
}

CdcTableStreamTabletMetrics::CdcTableStreamTabletMetrics(const scoped_refptr<MetricEntity>& entity)
    : GetChangesTabletMetrics(entity, GET_CHANGES_METRIC_PROTOTYPES(cdc_)),
      MINIT(cdc_wal_read_time),
      MINIT(cdc_intent_read_time),
      MINIT(cdc_getchanges_total_processing_latency) {}

Result<std::string> CdcTableStreamTabletMetrics::TEST_GetAttribute(const std::string& key) const {
  return entity_->TEST_GetAttributeFromMap(key);
}

#undef GET_CHANGES_METRIC_PROTOTYPES

CDCSDKTabletMetrics::CDCSDKTabletMetrics(const scoped_refptr<MetricEntity>& entity)
    : GINIT(cdcsdk_sent_lag_micros),
      MINIT(cdcsdk_traffic_sent),
      MINIT(cdcsdk_change_event_count),
      GINIT(cdcsdk_expiry_time_ms),
      GINIT(cdcsdk_last_sent_physicaltime),
      GINIT(cdcsdk_flush_lag),
      entity_(entity) {}

void CDCSDKTabletMetrics::ClearMetrics() {
  cdcsdk_sent_lag_micros->set_value(0);
  cdcsdk_traffic_sent.reset();
  cdcsdk_change_event_count.reset();
  cdcsdk_expiry_time_ms->set_value(0);
  cdcsdk_last_sent_physicaltime->set_value(0);
  cdcsdk_flush_lag->set_value(0);
}

Result<std::string> CDCSDKTabletMetrics::TEST_GetAttribute(const std::string& key) const {
  return entity_->TEST_GetAttributeFromMap(key);
}

CdcTableSlotMetrics::CdcTableSlotMetrics(const scoped_refptr<MetricEntity>& entity)
    : GINIT(cdcsdk_sent_lag_micros),
      GINIT(cdcsdk_flush_lag),
      MINIT(cdcsdk_traffic_sent),
      MINIT(cdcsdk_change_event_count),
      entity_(entity) {}

Result<std::string> CdcTableSlotMetrics::TEST_GetAttribute(const std::string& key) const {
  return entity_->TEST_GetAttributeFromMap(key);
}

CDCServerMetrics::CDCServerMetrics(const scoped_refptr<MetricEntity>& entity)
    : MINIT(cdc_rpc_proxy_count),
      MINIT(cdc_table_rpc_proxy_count),
      entity_(entity) { }
#undef MINIT
#undef GINIT

}  // namespace xrepl

} // namespace yb
