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

#include <unordered_set>

#include "yb/common/entity_ids_types.h"
#include "yb/common/hybrid_time.h"

namespace yb::master {

struct LeaderEpoch;

// A decision on which tables of a stream without a replica identity map have their history kept
// for before images, sent to their tablets with the request that sets retention barriers. See
// TableInfoPB::cdc_history_retention_required for what a tablet does with it.
struct CdcTableHistoryDecision {
  // Later than the time of every decision before it, see CdcsdkManager::PersistHistoryDecision.
  HybridTime time;
  // Of the tables that the request is sent for. The others are told that theirs is not kept.
  std::unordered_set<TableId> tables_requiring_history;
};

class CdcsdkManagerIf {
 public:
  virtual void RunBgTasks(const LeaderEpoch& epoch) = 0;

 protected:
  virtual ~CdcsdkManagerIf() = default;
};

} // namespace yb::master
