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
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once

#include <functional>

#include "yb/server/webserver.h"
#include "yb/util/metric_entity.h"
#include "yb/util/jsonwriter.h"

namespace yb {

class MetricRegistry;
class Webserver;
class FsManager;

namespace server {
class RpcServerBase;
}

// Adds a set of default path handlers to the webserver to display
// logs and configuration flags.
void AddDefaultPathHandlers(Webserver* webserver);

// Prints out memory allocation statistics.
void MemUsageHandler(const Webserver::WebRequest& req, Webserver::WebResponse* resp);

// Adds an endpoint to get metrics in JSON format.
void RegisterMetricsJsonHandler(
    Webserver* webserver, const MetricRegistry* const metrics,
    std::function<void(MetricPrometheusOptions*)> configure_prometheus_options = {});

// Adds an endpoint to display path usage.
void RegisterPathUsageHandler(Webserver* webserver, FsManager* fsmanager);

void RegisterTlsHandler(Webserver* webserver, server::RpcServerBase* server);

void ParseRequestOptions(
    const Webserver::WebRequest& req, MetricPrometheusOptions* prometheus_opts,
    MetricJsonOptions* json_opts = nullptr, JsonWriter::Mode* json_mode = nullptr);

// If the writer's metric filter failed, replaces the response with 400 Bad Request and return true.
bool RespondIfMetricFilterFailed(const PrometheusWriter& writer, Webserver::WebResponse* resp);

} // namespace yb
