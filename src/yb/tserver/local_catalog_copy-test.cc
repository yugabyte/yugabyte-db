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

#include <limits>

#include <gtest/gtest.h>

#include "yb/consensus/opid_util.h"

#include "yb/master/sys_catalog_constants.h"

#include "yb/tserver/local_catalog_copy.h"

#include "yb/util/test_util.h"

namespace yb::tserver {

class LocalCatalogCopyTest : public YBTest {};

TEST_F(LocalCatalogCopyTest, FixUpResetsMasterState) {
  tablet::RaftGroupReplicaSuperBlockPB superblock;
  superblock.set_raft_group_id(kLocalCatalogTabletId);
  superblock.set_primary_table_id(master::kSysCatalogTableId);
  OpId(7, 120).ToPB(superblock.mutable_last_flushed_change_metadata_op_id());
  superblock.set_restoration_hybrid_time(12345);
  superblock.add_active_restorations("restoration");
  superblock.set_cdc_min_replicated_index(10);
  OpId(1, 2).ToPB(superblock.mutable_cdc_sdk_min_checkpoint_op_id());
  superblock.set_cdc_sdk_safe_time(777);
  superblock.set_is_under_cdc_sdk_replication(true);
  superblock.set_is_under_xcluster_replication(true);
  superblock.add_hosted_stateful_services(StatefulServiceKind::TEST_ECHO);
  auto* kv_store = superblock.mutable_kv_store();
  kv_store->set_kv_store_id(kLocalCatalogTabletId);
  kv_store->add_snapshot_schedules("schedule");
  for (int i = 0; i != 2; ++i) {
    auto* table = kv_store->add_tables();
    table->set_table_id(Format("table-$0", i));
    table->set_wal_retention_secs(900);
    table->add_cdcsdk_schema_version_boundaries();
  }

  const OpId marker(5, 100);
  FixUpLocalCatalogSuperBlock(marker, &superblock);

  ASSERT_EQ(OpId::FromPB(superblock.last_flushed_change_metadata_op_id()), marker);
  ASSERT_FALSE(superblock.has_restoration_hybrid_time());
  ASSERT_EQ(superblock.active_restorations_size(), 0);
  ASSERT_FALSE(superblock.has_cdc_min_replicated_index());
  ASSERT_EQ(superblock.cdc_min_replicated_index(), std::numeric_limits<int64_t>::max());
  ASSERT_FALSE(superblock.has_cdc_sdk_min_checkpoint_op_id());
  ASSERT_FALSE(superblock.has_cdc_sdk_safe_time());
  ASSERT_FALSE(superblock.is_under_cdc_sdk_replication());
  ASSERT_FALSE(superblock.is_under_xcluster_replication());
  ASSERT_EQ(superblock.hosted_stateful_services_size(), 0);
  ASSERT_EQ(superblock.kv_store().snapshot_schedules_size(), 0);
  ASSERT_EQ(superblock.kv_store().tables_size(), 2);
  for (const auto& table : superblock.kv_store().tables()) {
    ASSERT_EQ(table.wal_retention_secs(), 0);
    ASSERT_EQ(table.cdcsdk_schema_version_boundaries_size(), 0);
  }
  // Identity is kept.
  ASSERT_EQ(superblock.raft_group_id(), kLocalCatalogTabletId);
  ASSERT_EQ(superblock.kv_store().kv_store_id(), kLocalCatalogTabletId);
  ASSERT_EQ(superblock.primary_table_id(), master::kSysCatalogTableId);
}

TEST_F(LocalCatalogCopyTest, RaftConfigIsSingleVoter) {
  const auto config = LocalCatalogRaftConfig("copy-uuid");
  ASSERT_EQ(config.committed_op_index(), consensus::kInvalidOpIdIndex);
  ASSERT_EQ(config.peers_size(), 1);
  ASSERT_EQ(config.peers(0).permanent_uuid(), "copy-uuid");
  ASSERT_EQ(config.peers(0).member_type(), consensus::PeerMemberType::VOTER);
}

TEST_F(LocalCatalogCopyTest, LocalTabletIdIsNotTheSysCatalogTabletId) {
  ASSERT_NE(std::string(kLocalCatalogTabletId), std::string(master::kSysCatalogTabletId));
  ASSERT_EQ(strlen(kLocalCatalogTabletId), strlen(master::kSysCatalogTabletId));
}

}  // namespace yb::tserver
