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

#include <optional>

#include "yb/common/common.pb.h"
#include "yb/common/hybrid_time.h"

#include "yb/docdb/consensus_frontier.h"
#include "yb/docdb/doc_vector_index.h"
#include "yb/docdb/key_bounds.h"

#include "yb/qlexpr/index.h"

#include "yb/rpc/thread_pool.h"

#include "yb/util/metrics.h"
#include "yb/util/priority_thread_pool.h"
#include "yb/util/test_util.h"

METRIC_DEFINE_entity(table);

namespace yb::docdb {

namespace {

class StubVectorIndexContext : public DocVectorIndexContext {
 public:
  Result<DocVectorIndexReverseMappingReaderPtr> CreateReverseMappingReader(
      const ReadHybridTime&, DocDBStatistics*) const override {
    return STATUS(NotSupported, "Not expected to be called");
  }

  const KeyBounds& key_bounds() const override {
    return KeyBounds::kNoBounds;
  }

  void WaitWalDurable(const OpId&) const override {}

  Status WaitAppliedWalDurable() const override {
    return Status::OK();
  }

  Result<HybridTime> DeletionsCutoff() const override {
    return HybridTime::kMin;
  }

  Result<DocHybridTime> IndexedTableTombstoneTime(const ReadHybridTime&) const override {
    return DocHybridTime::kInvalid;
  }
};

} // namespace

class DocVectorIndexTest : public YBTest {
 protected:
  Result<DocVectorIndexPtr> CreateIndex(
      std::optional<HnswBackend> backend,
      DocVectorIndexThreadPoolProvider thread_pool_provider = [] {
        return DocVectorIndexThreadPools{};
      }) {
    IndexInfoPB index_info_pb;
    index_info_pb.set_table_id("test_vector_index");
    auto& options = *index_info_pb.mutable_vector_idx_options();
    options.set_dist_type(PgVectorDistanceType::DIST_L2);
    options.set_idx_type(PgVectorIndexType::HNSW);
    options.set_dimensions(4);
    options.set_id("1");
    auto& hnsw = *options.mutable_hnsw();
    hnsw.set_m(16);
    hnsw.set_m0(32);
    hnsw.set_ef_construction(64);
    if (backend) {
      hnsw.set_backend(*backend);
    }

    return CreateDocVectorIndex(
        "T test: ", GetTestPath("vector_index"), std::move(thread_pool_provider), Slice(),
        TableWritesReverseMapping::kFalse,
        HybridTime::kMin,
        /* split_generation= */ 0, qlexpr::IndexInfo(index_info_pb, HybridTime::kInvalid),
        std::make_unique<StubVectorIndexContext>(), /* block_cache= */ nullptr,
        /* mem_tracker= */ nullptr,
        METRIC_ENTITY_table.Instantiate(&metric_registry_, "test"),
        /* insert_queue_mem_tracker= */ nullptr);
  }

  MetricRegistry metric_registry_;
};

TEST_F(DocVectorIndexTest, DeprecatedBackendNotSupported) {
  // Unset backend reads as DEPRECATED_USEARCH: such indexes predate block-based backends.
  for (auto backend : {std::optional<HnswBackend>(),
                       std::optional(HnswBackend::DEPRECATED_USEARCH),
                       std::optional(HnswBackend::DEPRECATED_HNSWLIB)}) {
    auto result = CreateIndex(backend);
    ASSERT_NOK(result);
    ASSERT_TRUE(result.status().IsNotSupported()) << result.status();
    ASSERT_STR_CONTAINS(result.status().ToString(), "drop the index before upgrading");
  }
}

// A forced stamp flushes the index first, as Tablet::ModifyFlushedFrontier does, so the frontiers
// of an earlier empty insert cannot raise the flushed OpId above the forced one. It also drops the
// large apply progress.
TEST_F(DocVectorIndexTest, ForcedStampFlushesFrontiersOfEmptyInserts) {
  rpc::ThreadPool thread_pool(rpc::ThreadPoolOptions {
    .name = "Vector index",
    .max_workers = 4,
  });
  PriorityThreadPool compaction_pool(/* max_running_tasks= */ 1);
  auto compaction_token = std::make_shared<PriorityThreadPoolToken>(compaction_pool);
  auto index = ASSERT_RESULT(CreateIndex(
      HnswBackend::YB_HNSW_HNSWLIB, [&thread_pool, &compaction_token] {
        return DocVectorIndexThreadPools {
          .thread_pool = &thread_pool,
          .insert_thread_pool = &thread_pool,
          .compaction_token = compaction_token,
        };
      }));

  ConsensusFrontiers frontiers;
  frontiers.Largest().set_op_id(OpId(1, 10));
  frontiers.Largest().UpdateLargeApply(
      TransactionId::GenerateRandom(),
      LargeApplyProgress { .part = LARGE_APPLY_START, .state = {} });
  auto batch = index->CreateInsertBatch();
  ASSERT_OK(index->Insert(std::move(*batch), InsertOptions { .frontiers = &frontiers }));

  const OpId kForcedOpId(1, 5);
  ConsensusFrontier stamp;
  stamp.set_op_id(kForcedOpId);
  ASSERT_OK(index->ModifyFlushedFrontier(stamp, rocksdb::FrontierModificationMode::kForce));
  auto flushed = index->GetFlushedFrontier();
  ASSERT_TRUE(flushed);
  ASSERT_EQ(flushed->op_id(), kForcedOpId);
  ASSERT_TRUE(flushed->large_applies().empty());

  index->StartShutdown();
  index->CompleteShutdown();
}

} // namespace yb::docdb
