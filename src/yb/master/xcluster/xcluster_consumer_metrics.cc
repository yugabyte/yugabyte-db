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
#include "yb/master/xcluster/xcluster_consumer_metrics.h"

#include <algorithm>

#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/metrics.h"
#include "yb/util/monotime.h"
#include "yb/util/trace.h"

// Cluster wide metrics
METRIC_DEFINE_gauge_uint64(
    cluster, consumer_safe_time_lag, "XCluster consumer lag between current time and safe time",
    yb::MetricUnit::kMilliseconds,
    "Lag in ms of xCluster consumer's safe time compared to the current time. Can indicate if "
    "there are namespace wide replication issues.");

METRIC_DEFINE_gauge_uint64(
    cluster, consumer_safe_time_skew, "XCluster consumer safe time skew",
    yb::MetricUnit::kMilliseconds,
    "Difference in ms between the max xCluster safe time and min safe time within a namespace. Can "
    "indicate if there is an issue with a single replication stream.");

METRIC_DEFINE_gauge_uint64(
    cluster, cdc_consumer_safe_time_lag, "CDC table lag between current time and CDC safe time",
    yb::MetricUnit::kMilliseconds,
    "Lag in ms of the CDC safe time of a database compared to the current time. Can indicate that "
    "the changes of the database are late to reach its CDC table.");

METRIC_DEFINE_gauge_uint64(
    cluster, cdc_consumer_safe_time_skew, "CDC table safe time skew",
    yb::MetricUnit::kMilliseconds,
    "Difference in ms between the max safe time of the polled tablets of a database and its CDC "
    "safe time. Can indicate that the poller of a single tablet is behind.");

METRIC_DECLARE_entity(cluster);

namespace yb {
namespace xcluster {

namespace {

struct SafeTimeGaugePrototypes {
  const GaugePrototype<uint64_t>& lag;
  const GaugePrototype<uint64_t>& skew;
};

SafeTimeGaugePrototypes GaugePrototypes(SafeTimeMetricsKind kind) {
  switch (kind) {
    case SafeTimeMetricsKind::kXCluster:
      return {METRIC_consumer_safe_time_lag, METRIC_consumer_safe_time_skew};
    case SafeTimeMetricsKind::kCdcTable:
      return {METRIC_cdc_consumer_safe_time_lag, METRIC_cdc_consumer_safe_time_skew};
  }
  FATAL_INVALID_ENUM_VALUE(SafeTimeMetricsKind, kind);
}

scoped_refptr<MetricEntity> InstantiateEntity(
    MetricRegistry* metric_registry, SafeTimeMetricsKind kind, const NamespaceId& namespace_id) {
  MetricEntity::AttributeMap attrs;
  attrs["namespace_id"] = namespace_id;
  return METRIC_ENTITY_cluster.Instantiate(
      metric_registry, SafeTimeMetricsEntityId(kind, namespace_id), attrs);
}

}  // namespace

std::string SafeTimeMetricsEntityId(SafeTimeMetricsKind kind, const NamespaceId& namespace_id) {
  switch (kind) {
    case SafeTimeMetricsKind::kXCluster:
      return namespace_id;
    case SafeTimeMetricsKind::kCdcTable:
      return Format("cdc_table:$0", namespace_id);
  }
  FATAL_INVALID_ENUM_VALUE(SafeTimeMetricsKind, kind);
}

std::optional<SafeTimeLagAndSkew> ComputeSafeTimeLagAndSkew(
    HybridTime safe_time, HybridTime max_safe_time, uint64_t now_micros) {
  if (safe_time.is_special() || max_safe_time.is_special()) {
    return std::nullopt;
  }
  DCHECK_GE(max_safe_time, safe_time);

  SafeTimeLagAndSkew result;
  // Note conversion to milliseconds.
  result.skew_ms = std::max(max_safe_time, safe_time).PhysicalDiff(safe_time).ToMilliseconds();
  const auto safe_time_micros = safe_time.GetPhysicalValueMicros();
  if (now_micros > safe_time_micros) {
    result.lag_ms = (now_micros - safe_time_micros) / MonoTime::kMicrosecondsPerMillisecond;
  }
  return result;
}

XClusterConsumerClusterMetrics::XClusterConsumerClusterMetrics(
    MetricRegistry* metric_registry, SafeTimeMetricsKind kind, const NamespaceId& namespace_id)
    : entity_(InstantiateEntity(metric_registry, kind, namespace_id)) {
  const auto prototypes = GaugePrototypes(kind);
  consumer_safe_time_lag = prototypes.lag.Instantiate(entity_, 0);
  consumer_safe_time_skew = prototypes.skew.Instantiate(entity_, 0);
}

void XClusterConsumerClusterMetrics::Set(const SafeTimeLagAndSkew& lag_and_skew) {
  consumer_safe_time_skew->set_value(lag_and_skew.skew_ms);
  consumer_safe_time_lag->set_value(lag_and_skew.lag_ms);
}

}  // namespace xcluster
}  // namespace yb
