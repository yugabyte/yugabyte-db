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

#include "yb/master/cdcsdk_manager_if.h"
#include "yb/master/master_fwd.h"

namespace yb::master {

class CdcsdkManager : public CdcsdkManagerIf {
 public:
  explicit CdcsdkManager(
      Master& master, CatalogManager& catalog_manager, SysCatalogTable& sys_catalog);

  ~CdcsdkManager() override;

  void RunBgTasks(const LeaderEpoch& epoch) override;

 private:
  CatalogManager& catalog_manager_;

  // Set once pg_inherits has been queued for existing streams after the AutoFlag is promoted.
  bool pg_inherits_backfill_queued_ = false;
};

}  // namespace yb::master
