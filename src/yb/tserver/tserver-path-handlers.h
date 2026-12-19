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

#include <string>
#include <sstream>
#include <vector>

#include "yb/gutil/macros.h"
#include "yb/server/webserver.h"

namespace yb {

class Schema;

namespace consensus {
class ConsensusStatePB;
} // namespace consensus

namespace tserver {

class TabletServer;

class TabletServerPathHandlers {
 public:
  explicit TabletServerPathHandlers(TabletServer* tserver)
    : tserver_(tserver) {
  }

  ~TabletServerPathHandlers();

  Status Register(Webserver* server);

 private:
  void HandleTablesPage(const Webserver::WebRequest& req,
                        Webserver::WebResponse* resp);
  void HandleTabletsPage(const Webserver::WebRequest& req,
                         Webserver::WebResponse* resp);
  void HandleOperationsPage(const Webserver::WebRequest& req,
                            Webserver::WebResponse* resp);
  void HandleRemoteBootstrapsPage(const Webserver::WebRequest& req,
                                  Webserver::WebResponse* resp);
  void HandleObjectLocksPage(const Webserver::WebRequest& req, Webserver::WebResponse* resp);
  void HandleCgroupsPage(const Webserver::WebRequest& req, Webserver::WebResponse* resp);
  void HandleDashboardsPage(const Webserver::WebRequest& req,
                            Webserver::WebResponse* resp);
  void HandleIntentsDBPage(const Webserver::WebRequest& req,
                           Webserver::WebResponse* resp);
  void HandleMaintenanceManagerPage(const Webserver::WebRequest& req,
                                    Webserver::WebResponse* resp);
  void HandleXClusterPage(const Webserver::WebRequest& req, Webserver::WebResponse* resp);
  void HandleXClusterJSON(const Webserver::WebRequest& req, Webserver::WebResponse* resp);
  void HandleCdcTablePage(const Webserver::WebRequest& req, Webserver::WebResponse* resp);
  void HandleCdcTableJSON(const Webserver::WebRequest& req, Webserver::WebResponse* resp);
  void HandleHealthCheck(const Webserver::WebRequest& req,
                         Webserver::WebResponse* resp);
  void HandleVersionInfoDump(const Webserver::WebRequest& req,
                              Webserver::WebResponse* resp);
  void HandleListMasterServers(const Webserver::WebRequest& req,
                               Webserver::WebResponse* resp);
  void HandleEncryptionKeyReportJSON(
      const Webserver::WebRequest& req, Webserver::WebResponse* resp);
  void HandleTabletsJSON(const Webserver::WebRequest& req,
                         Webserver::WebResponse* resp);
  void HandleSnapshotsPage(const Webserver::WebRequest& req,
                           Webserver::WebResponse* resp);
  void HandleTabletMetaCacheJSON(const Webserver::WebRequest& req, Webserver::WebResponse* resp);

  std::string ConsensusStatePBToHtml(const consensus::ConsensusStatePB& cstate) const;
  std::string GetDashboardLine(const std::string& link,
                               const std::string& text, const std::string& desc);
  void OutputConnectivity(std::ostream& output);

  TabletServer* const tserver_;

  DISALLOW_COPY_AND_ASSIGN(TabletServerPathHandlers);
};

} // namespace tserver
} // namespace yb
