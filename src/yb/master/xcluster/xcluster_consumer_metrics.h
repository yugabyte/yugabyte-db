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
#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "yb/common/entity_ids_types.h"
#include "yb/common/hybrid_time.h"

#include "yb/gutil/ref_counted.h"

#include "yb/util/enums.h"

namespace yb {

class Counter;
template <class T>
class AtomicGauge;
class Histogram;
class MetricEntity;
class MetricRegistry;

namespace xcluster {

// What the safe time of a namespace is tracked for. A namespace that is an xCluster target and
// has a CDC table has one safe time and the gauges of both kinds, each kind under its own names
// and on its own entity, so that neither is taken for the other.
YB_DEFINE_ENUM(SafeTimeMetricsKind, (kXCluster)(kCdcTable));

// The id of the cluster entity that has the gauges of the kind for the namespace.
std::string SafeTimeMetricsEntityId(SafeTimeMetricsKind kind, const NamespaceId& namespace_id);

struct SafeTimeLagAndSkew {
  // Current time - min (current) safe time.
  uint64_t lag_ms = 0;
  // Max safe time - min (current) safe time.
  uint64_t skew_ms = 0;
};

// The lag and skew of a namespace with the given safe time, whose most caught up tablet is at
// max_safe_time. nullopt while either is not a time. The lag is 0 if the safe time is ahead of
// now_micros, which it can be since clocks are not synced.
std::optional<SafeTimeLagAndSkew> ComputeSafeTimeLagAndSkew(
    HybridTime safe_time, HybridTime max_safe_time, uint64_t now_micros);

// Container for all metrics pertaining to the entire cluster: the safe time gauges of one kind
// for one namespace.
class XClusterConsumerClusterMetrics {
 public:
  XClusterConsumerClusterMetrics(
      MetricRegistry* metric_registry, SafeTimeMetricsKind kind, const NamespaceId& namespace_id);

  void Set(const SafeTimeLagAndSkew& lag_and_skew);

  const scoped_refptr<MetricEntity>& entity() const { return entity_; }

  // Named after the xCluster gauges. Of kind kCdcTable, they are the cdc_ ones.
  // Safe time lag is current time - min (current) safe time.
  scoped_refptr<AtomicGauge<uint64_t>> consumer_safe_time_lag;
  // Skew is max safe time - min (current) safe time.
  scoped_refptr<AtomicGauge<uint64_t>> consumer_safe_time_skew;

 private:
  scoped_refptr<MetricEntity> entity_;
};

}  // namespace xcluster
}  // namespace yb
