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

#include "yb/util/mem_tracker.h"

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yb/gutil/strings/human_readable.h"

#include "yb/tserver/server_main_util.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/flags.h"
#include "yb/util/monotime.h"
#include "yb/util/result.h"
#include "yb/util/scope_exit.h"
#include "yb/util/size_literals.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/stopwatch.h"
#include "yb/util/test_macros.h"
#include "yb/util/tcmalloc_impl_util.h"
#include "yb/util/tcmalloc_util.h"

#if YB_GOOGLE_TCMALLOC
#include <tcmalloc/internal/parameter_accessors.h>
#endif

DECLARE_bool(mem_tracker_include_pageheap_free_in_root_consumption);
DECLARE_double(mem_tracker_external_consumption_accuracy_percentage);
DECLARE_int32(memory_limit_soft_percentage);
DECLARE_int64(mem_tracker_tcmalloc_gc_release_bytes);
DECLARE_int64(mem_tracker_update_consumption_interval_us);
DECLARE_int64(tcmalloc_background_release_rate_bytes_per_sec);
DECLARE_int64(TEST_tcmalloc_gc_soft_limit_bytes);
DECLARE_int64(tcmalloc_soft_limit_release_chunk_bytes);
DECLARE_int64(tcmalloc_soft_limit_release_pause_us);
DECLARE_int32(tcmalloc_skip_subrelease_long_interval_secs);
DECLARE_int32(tcmalloc_skip_subrelease_short_interval_secs);

using namespace std::literals;

namespace yb {

using std::equal_to;
using std::hash;
using std::pair;
using std::shared_ptr;
using std::string;
using std::unordered_map;
using std::vector;

TEST(MemTrackerTest, SingleTrackerNoLimit) {
  shared_ptr<MemTracker> t = MemTracker::CreateTracker("t");
  EXPECT_FALSE(t->has_limit());
  t->Consume(10);
  EXPECT_EQ(t->consumption(), 10);
  t->Consume(10);
  EXPECT_EQ(t->consumption(), 20);
  t->Release(15);
  EXPECT_EQ(t->consumption(), 5);
  EXPECT_FALSE(t->LimitExceeded());
  t->Release(5);
  EXPECT_EQ(t->consumption(), 0);
}

TEST(MemTrackerTest, SingleTrackerWithLimit) {
  shared_ptr<MemTracker> t = MemTracker::CreateTracker(11, "t");
  EXPECT_TRUE(t->has_limit());
  t->Consume(10);
  EXPECT_EQ(t->consumption(), 10);
  EXPECT_FALSE(t->LimitExceeded());
  t->Consume(10);
  EXPECT_EQ(t->consumption(), 20);
  EXPECT_TRUE(t->LimitExceeded());
  t->Release(15);
  EXPECT_EQ(t->consumption(), 5);
  EXPECT_FALSE(t->LimitExceeded());
  t->Release(5);
}

TEST(MemTrackerTest, TrackerHierarchy) {
  shared_ptr<MemTracker> p = MemTracker::CreateTracker(100, "p");
  shared_ptr<MemTracker> c1 = MemTracker::CreateTracker(80, "c1", p);
  shared_ptr<MemTracker> c2 = MemTracker::CreateTracker(50, "c2", p);

  // everything below limits
  c1->Consume(60);
  EXPECT_EQ(c1->consumption(), 60);
  EXPECT_FALSE(c1->LimitExceeded());
  EXPECT_FALSE(c1->AnyLimitExceeded());
  EXPECT_EQ(c2->consumption(), 0);
  EXPECT_FALSE(c2->LimitExceeded());
  EXPECT_FALSE(c2->AnyLimitExceeded());
  EXPECT_EQ(p->consumption(), 60);
  EXPECT_FALSE(p->LimitExceeded());
  EXPECT_FALSE(p->AnyLimitExceeded());

  // p goes over limit
  c2->Consume(50);
  EXPECT_EQ(c1->consumption(), 60);
  EXPECT_FALSE(c1->LimitExceeded());
  EXPECT_TRUE(c1->AnyLimitExceeded());
  EXPECT_EQ(c2->consumption(), 50);
  EXPECT_FALSE(c2->LimitExceeded());
  EXPECT_TRUE(c2->AnyLimitExceeded());
  EXPECT_EQ(p->consumption(), 110);
  EXPECT_TRUE(p->LimitExceeded());

  // c2 goes over limit, p drops below limit
  c1->Release(20);
  c2->Consume(10);
  EXPECT_EQ(c1->consumption(), 40);
  EXPECT_FALSE(c1->LimitExceeded());
  EXPECT_FALSE(c1->AnyLimitExceeded());
  EXPECT_EQ(c2->consumption(), 60);
  EXPECT_TRUE(c2->LimitExceeded());
  EXPECT_TRUE(c2->AnyLimitExceeded());
  EXPECT_EQ(p->consumption(), 100);
  EXPECT_FALSE(p->LimitExceeded());
  c1->Release(40);
  c2->Release(60);
}

namespace {

class GcTest : public GarbageCollector {
 public:
  static const int NUM_RELEASE_BYTES = 1;

  explicit GcTest(MemTracker* tracker) : tracker_(tracker) {}

  void CollectGarbage(size_t required) override { tracker_->Release(NUM_RELEASE_BYTES); }

 private:
  MemTracker* tracker_;
};

} // namespace

TEST(MemTrackerTest, GcFunctions) {
  shared_ptr<MemTracker> t = MemTracker::CreateTracker(10, "");
  ASSERT_TRUE(t->has_limit());

  t->Consume(9);
  EXPECT_FALSE(t->LimitExceeded());

  // Test TryConsume()
  EXPECT_FALSE(t->TryConsume(2));
  EXPECT_EQ(t->consumption(), 9);
  EXPECT_FALSE(t->LimitExceeded());

  // Attach GcFunction that releases 1 byte
  auto gc = std::make_shared<GcTest>(t.get());
  t->AddGarbageCollector(gc);
  EXPECT_TRUE(t->TryConsume(2));
  EXPECT_EQ(t->consumption(), 10);
  EXPECT_FALSE(t->LimitExceeded());

  // GcFunction will be called even though TryConsume() fails
  EXPECT_FALSE(t->TryConsume(2));
  EXPECT_EQ(t->consumption(), 9);
  EXPECT_FALSE(t->LimitExceeded());

  // GcFunction won't be called
  EXPECT_TRUE(t->TryConsume(1));
  EXPECT_EQ(t->consumption(), 10);
  EXPECT_FALSE(t->LimitExceeded());

  // Test LimitExceeded()
  t->Consume(1);
  EXPECT_EQ(t->consumption(), 11);
  EXPECT_FALSE(t->LimitExceeded());
  EXPECT_EQ(t->consumption(), 10);

  // Add more GcFunctions, test that we only call them until the limit is no longer
  // exceeded
  auto gc2 = std::make_shared<GcTest>(t.get());
  t->AddGarbageCollector(gc2);
  auto gc3 = std::make_shared<GcTest>(t.get());
  t->AddGarbageCollector(gc3);
  t->Consume(1);
  EXPECT_EQ(t->consumption(), 11);
  EXPECT_FALSE(t->LimitExceeded());
  EXPECT_EQ(t->consumption(), 10);
  t->Release(10);
}

TEST(MemTrackerTest, STLContainerAllocator) {
  shared_ptr<MemTracker> t = MemTracker::CreateTracker("t");
  MemTrackerAllocator<int> vec_alloc(t);
  MemTrackerAllocator<pair<const int, int>> map_alloc(t);

  // Simple test: use the allocator in a vector.
  {
    vector<int, MemTrackerAllocator<int> > v(vec_alloc);
    ASSERT_EQ(0, t->consumption());
    v.reserve(5);
    ASSERT_EQ(5 * sizeof(int), t->consumption());
    v.reserve(10);
    ASSERT_EQ(10 * sizeof(int), t->consumption());
  }
  ASSERT_EQ(0, t->consumption());

  // Complex test: use it in an unordered_map, where it must be rebound in
  // order to allocate the map's buckets.
  {
    unordered_map<int, int, hash<int>, equal_to<int>, MemTrackerAllocator<pair<const int, int>>> um(
        10,
        hash<int>(),
        equal_to<int>(),
        map_alloc);

    // Don't care about the value (it depends on map internals).
    ASSERT_GT(t->consumption(), 0);
  }
  ASSERT_EQ(0, t->consumption());
}

TEST(MemTrackerTest, FindFunctionsTakeOwnership) {
  // In each test, ToString() would crash if the MemTracker is destroyed when
  // 'm' goes out of scope.

  shared_ptr<MemTracker> ref;
  {
    shared_ptr<MemTracker> m = MemTracker::CreateTracker("test");
    ref = MemTracker::FindTracker(m->id());
    ASSERT_TRUE(ref != nullptr);
  }
  LOG(INFO) << ref->ToString();
  ref.reset();

  {
    shared_ptr<MemTracker> m = MemTracker::CreateTracker("test");
    ref = MemTracker::FindOrCreateTracker(m->id());
  }
  LOG(INFO) << ref->ToString();
  ref.reset();

  vector<shared_ptr<MemTracker> > refs;
  {
    shared_ptr<MemTracker> m = MemTracker::CreateTracker("test");
    refs = MemTracker::ListTrackers();
  }
  for (const shared_ptr<MemTracker>& r : refs) {
    LOG(INFO) << r->ToString();
  }
  refs.clear();
}

TEST(MemTrackerTest, ScopedTrackedConsumption) {
  shared_ptr<MemTracker> m = MemTracker::CreateTracker("test");
  ASSERT_EQ(0, m->consumption());
  {
    ScopedTrackedConsumption consumption(m, 1);
    ASSERT_EQ(1, m->consumption());

    consumption.Reset(3);
    ASSERT_EQ(3, m->consumption());
  }
  ASSERT_EQ(0, m->consumption());
}

TEST(MemTrackerTest, SoftLimitExceeded) {
  const int kNumIters = 100000;
  const int kMemLimit = 1000;
  google::FlagSaver saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_memory_limit_soft_percentage) = 0;
  shared_ptr<MemTracker> m = MemTracker::CreateTracker(kMemLimit, "test");

  // Consumption is 0; the soft limit is never exceeded.
  for (int i = 0; i < kNumIters; i++) {
    ASSERT_FALSE(m->SoftLimitExceeded(0.0 /* score */).exceeded);
  }

  // Consumption is half of the actual limit, so we expect to exceed the soft
  // limit roughly half the time.
  ScopedTrackedConsumption consumption(m, kMemLimit / 2);
  int exceeded_count = 0;
  for (int i = 0; i < kNumIters; i++) {
    auto soft_limit_exceeded_result = m->SoftLimitExceeded(0.0 /* score */);
    if (soft_limit_exceeded_result.exceeded) {
      exceeded_count++;
      ASSERT_NEAR(50, soft_limit_exceeded_result.current_capacity_pct, 0.1);
    }
  }
  double exceeded_pct = static_cast<double>(exceeded_count) / kNumIters * 100;
  ASSERT_TRUE(exceeded_pct > 47 && exceeded_pct < 52);

  // Consumption is over the limit; the soft limit is always exceeded.
  consumption.Reset(kMemLimit + 1);
  for (int i = 0; i < kNumIters; i++) {
    auto soft_limit_exceeded_result = m->SoftLimitExceeded(0.0 /* score */);
    ASSERT_TRUE(soft_limit_exceeded_result.exceeded);
    ASSERT_NEAR(100, soft_limit_exceeded_result.current_capacity_pct, 0.1);
  }
}

#if YB_TCMALLOC_ENABLED
TEST(MemTrackerTest, TcMallocRootTracker) {
  MemTracker::TEST_SetReleasedMemorySinceGC(0);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_mem_tracker_update_consumption_interval_us) = 100000;
  const auto kWaitTimeout = std::chrono::microseconds(
      FLAGS_mem_tracker_update_consumption_interval_us * 2);
  shared_ptr<MemTracker> root = MemTracker::GetRootTracker();

  // The root tracker's consumption and tcmalloc should agree.
  // Sleep to be sure that MaybeUpdateConsumption will take action.
  int64_t value = 0;
  ASSERT_OK(WaitFor([root, &value] {
    value = GetTCMallocActualHeapSizeBytes();
    return root->GetUpdatedConsumption() == value;
  }, kWaitTimeout, "Consumption actualized"));

  // Explicit Consume() and Release() should have effect.
  root->Consume(100);
  ASSERT_EQ(value + 100, root->consumption());
  root->Release(3);
  ASSERT_EQ(value + 100 - 3, root->consumption());

  const int64_t alloc_size = 4_MB;
  {
    // If we allocate something really big, we should see a change.
    std::unique_ptr<char[]> big_alloc(new char[alloc_size]);
    // clang in release mode can optimize out the above allocation unless
    // we do something with the pointer... so we just log it.
    VLOG(8) << static_cast<void*>(big_alloc.get());
    ASSERT_GE(root->GetUpdatedConsumption(true /* force */), value + alloc_size);
  }

  // The freed memory should go to the pageheap free bytes.
  ASSERT_GE(GetTCMallocPageHeapFreeBytes(), alloc_size);

  if (FLAGS_mem_tracker_include_pageheap_free_in_root_consumption) {
    // If we are including pageheap free size, consumption should stay the same.
    ASSERT_EQ(root->GetUpdatedConsumption(true /* force */), value + alloc_size);
  } else {
    // Consumption should decrease to near the original after the deallocation when
    // pageheap_free_bytes is not counted towards root consumption (the new default mode after
    // D24883). Allocations made meanwhile, by any thread, can take a few more tcmalloc pages.
    ASSERT_NEAR(root->GetUpdatedConsumption(true /* force */), value, 64_KB);
  }
}

TEST(MemTrackerTest, TcMallocGC) {
  MemTracker::TEST_SetReleasedMemorySinceGC(0);
  shared_ptr<MemTracker> root = MemTracker::GetRootTracker();
  // Set a low GC threshold, so we can manage it easily in the test.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_mem_tracker_tcmalloc_gc_release_bytes) = 1_MB;
  // Allocate something bigger than the threshold.
  std::unique_ptr<char[]> big_alloc(new char[4_MB]);
  // clang in release mode can optimize out the above allocation unless
  // we do something with the pointer... so we just log it.
  VLOG(8) << static_cast<void*>(big_alloc.get());
  // Check overhead at start of the test.
  auto overhead_before = GetTCMallocPageHeapFreeBytes();
  LOG(INFO) << "Initial overhead " << overhead_before;
  // Clear the memory, so tcmalloc gets free bytes.
  big_alloc.reset();
  // Check the overhead afterwards, should clearly be higher.
  auto overhead_after = GetTCMallocPageHeapFreeBytes();
  LOG(INFO) << "Post-free overhead " << overhead_after;
  ASSERT_GT(overhead_after, overhead_before);
  // Release up to the threshold. We only GC after we cross it, so nothing should happen now.
  root->Release(1_MB);
  ASSERT_EQ(overhead_after, GetTCMallocPageHeapFreeBytes());
  // Now we go over the limit and trigger a GC.
  root->Release(1);
  auto overhead_final = GetTCMallocPageHeapFreeBytes();
  LOG(INFO) << "Final overhead " << overhead_final;
  ASSERT_GT(overhead_after, overhead_final);
}

namespace {

Status CheckRootConsumptionAccuracy(bool dump_values = false) {
  auto root = MemTracker::GetRootTracker();
  const auto root_consumption = root->consumption();
  const auto real_consumption = GetTCMallocActualHeapSizeBytes();
  const auto delta = root_consumption - real_consumption;
  const auto allowed_delta =
      root->soft_limit() * FLAGS_mem_tracker_external_consumption_accuracy_percentage / 100;
  if (dump_values) {
    LOG(INFO) << "Root mem tracker consumption: "
              << HumanReadableNumBytes::ToString(root_consumption);
    LOG(INFO) << "Real consumption: " << HumanReadableNumBytes::ToString(real_consumption);
    LOG(INFO) << "Delta: " << HumanReadableNumBytes::ToString(delta);
    LOG(INFO) << "Allowed delta: " << HumanReadableNumBytes::ToString(allowed_delta);
  }
  if (abs(delta) <= allowed_delta) {
    return Status::OK();
  }
  return STATUS_FORMAT(
      InternalError,
      "Root mem tracker consumption bias is too much, tracker consumption: $0, real consumption: "
      "$1, delta: $2, allowed delta: $3",
      root_consumption, real_consumption, delta, allowed_delta);
}

} // namespace

// Tests that root memtracker consumption accuracy is within
// mem_tracker_external_consumption_accuracy_percentage comparing to external source
// (TCMalloc stats).
TEST(MemTrackerTest, RootConsumptionAccuracy) {
  constexpr auto kAllocationSize = 1_MB;

  MemTracker::TEST_SetReleasedMemorySinceGC(0);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_mem_tracker_update_consumption_interval_us) =
      MonoDelta(3600s).ToMicroseconds();

  auto root = MemTracker::GetRootTracker();
  auto child = MemTracker::CreateTracker("child", root);

  ASSERT_OK(CheckRootConsumptionAccuracy());

  const size_t kMaxNumAllocations = root->soft_limit() / kAllocationSize / 10;
  EXPECT_GE(kMaxNumAllocations, 1);

  for (size_t i = 0; i < kMaxNumAllocations; ++i) {
    if (child->TryConsume(kAllocationSize)) {
      ASSERT_OK(CheckRootConsumptionAccuracy());
      child->Release(kAllocationSize);
      ASSERT_OK(CheckRootConsumptionAccuracy());
    }
  }

  // Make sure after both TryConsume and Consume, root memtracker still within required accuracy
  // comparing to TCMalloc stats during mem_tracker_update_consumption_interval_us period.
  for (bool use_try_consume : {false, true}) {
    for (auto num_allocations : std::initializer_list<size_t>{ 1, 5, 10, kMaxNumAllocations }) {
      LOG(INFO) << "use_try_consume: " << use_try_consume
                << ", num_allocations: " << num_allocations
                << ", child consumption: " << child->consumption();
      std::vector<std::pair<std::unique_ptr<uint8_t[]>, ScopedTrackedConsumption>> allocations;
      for (size_t i = 0; i < num_allocations; ++i) {
        if (!use_try_consume || child->TryConsume(kAllocationSize)) {
          ASSERT_OK(CheckRootConsumptionAccuracy());
          allocations.emplace_back(
              new uint8_t[kAllocationSize],
              ScopedTrackedConsumption(child, kAllocationSize, AlreadyConsumed(use_try_consume)));
          auto status = CheckRootConsumptionAccuracy();
          ASSERT_TRUE(status.ok()) << "Failed at iteration: " << i
                                   << " allocated: " << kAllocationSize * i << ": " << status;
        }
      }
      ASSERT_OK(CheckRootConsumptionAccuracy(true));
      // This will update consumption based on TCMalloc stats ignoring all flags.
      root->MaybeUpdateConsumption(/* force = */ true);
      ASSERT_OK(CheckRootConsumptionAccuracy(true));
      // This will release memory from both TCMalloc and memtracker.
      allocations.clear();
      ASSERT_OK(CheckRootConsumptionAccuracy(true));
    }
  }
}

#if YB_GOOGLE_TCMALLOC
TEST(MemTrackerTest, TcMallocBackgroundRelease) {
  constexpr int64_t kReleaseRate = 16_MB;
  ASSERT_OK(SET_FLAG(tcmalloc_background_release_rate_bytes_per_sec, kReleaseRate));
  ASSERT_OK(StartTCMallocBackgroundThread());
  // Restore the burst release for the tests that run after this one in the same process.
  auto se = ScopeExit([] {
    CHECK_OK(SET_FLAG(tcmalloc_background_release_rate_bytes_per_sec, int64_t{0}));
  });
  // Pause the background release without changing the flag, so that nothing is released unless
  // the thread that frees memory releases it.
  tcmalloc::MallocExtension::SetBackgroundReleaseRate(
      tcmalloc::MallocExtension::BytesPerSecond{0});

  auto root = MemTracker::GetRootTracker();
  MemTracker::TEST_SetReleasedMemorySinceGC(0);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_mem_tracker_tcmalloc_gc_release_bytes) = 1_MB;
  std::unique_ptr<char[]> big_alloc(new char[4_MB]);
  VLOG(8) << static_cast<void*>(big_alloc.get());
  auto overhead_before = GetTCMallocPageHeapFreeBytes();
  big_alloc.reset();
  auto overhead_after = GetTCMallocPageHeapFreeBytes();
  LOG(INFO) << "Overhead before free: " << overhead_before << ", after free: " << overhead_after;
  ASSERT_GT(overhead_after, overhead_before);

  // Crossing the GC threshold does not release memory. Other allocations can still take a few free
  // pages.
  root->Release(1_MB + 1);
  ASSERT_GT(GetTCMallocPageHeapFreeBytes(), overhead_after - static_cast<int64_t>(1_MB));

  ASSERT_OK(SET_FLAG(tcmalloc_background_release_rate_bytes_per_sec, kReleaseRate));
  ASSERT_OK(WaitFor(
      [overhead_after] { return GetTCMallocPageHeapFreeBytes() < overhead_after; }, 10s,
      "Background thread releases free memory"));

  ASSERT_OK(SET_FLAG(tcmalloc_skip_subrelease_short_interval_secs, 5));
  ASSERT_OK(SET_FLAG(tcmalloc_skip_subrelease_long_interval_secs, 20));
  ASSERT_EQ(tcmalloc::MallocExtension::GetSkipSubreleaseShortInterval(), absl::Seconds(5));
  ASSERT_EQ(tcmalloc::MallocExtension::GetSkipSubreleaseLongInterval(), absl::Seconds(20));

  if (&TCMalloc_Internal_GetHugeRegionDemandBasedRelease != nullptr) {
    ASSERT_TRUE(TCMalloc_Internal_GetHugeRegionDemandBasedRelease());
    ASSERT_OK(SET_FLAG(tcmalloc_background_release_rate_bytes_per_sec, int64_t{0}));
    ASSERT_FALSE(TCMalloc_Internal_GetHugeRegionDemandBasedRelease());
  }
}

TEST(MemTrackerTest, TcMallocBackgroundReleaseAboveSoftLimit) {
  constexpr int64_t kReleaseRate = 16_MB;
  ASSERT_OK(SET_FLAG(tcmalloc_background_release_rate_bytes_per_sec, kReleaseRate));
  ASSERT_OK(StartTCMallocBackgroundThread());
  auto se = ScopeExit([] {
    CHECK_OK(SET_FLAG(tcmalloc_background_release_rate_bytes_per_sec, int64_t{0}));
    CHECK_OK(SET_FLAG(TEST_tcmalloc_gc_soft_limit_bytes, int64_t{-1}));
  });
  // Pause the background release, so that only the thread that frees memory can release it.
  tcmalloc::MallocExtension::SetBackgroundReleaseRate(
      tcmalloc::MallocExtension::BytesPerSecond{0});
  // Any TCMalloc heap is above this limit, even though root consumption is not.
  ASSERT_OK(SET_FLAG(TEST_tcmalloc_gc_soft_limit_bytes, int64_t{1}));

  auto root = MemTracker::GetRootTracker();
  MemTracker::TEST_SetReleasedMemorySinceGC(0);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_mem_tracker_tcmalloc_gc_release_bytes) = 1_MB;
  std::unique_ptr<char[]> big_alloc(new char[4_MB]);
  VLOG(8) << static_cast<void*>(big_alloc.get());
  auto overhead_before = GetTCMallocPageHeapFreeBytes();
  big_alloc.reset();
  auto overhead_after = GetTCMallocPageHeapFreeBytes();
  LOG(INFO) << "Overhead before free: " << overhead_before << ", after free: " << overhead_after;
  ASSERT_GT(overhead_after, overhead_before);

  // Crossing the GC threshold releases memory inline, as without the background thread.
  root->Release(1_MB + 1);
  ASSERT_LT(GetTCMallocPageHeapFreeBytes(), overhead_after);
}

TEST(MemTrackerTest, TcMallocBackgroundReleaseAboveSoftLimitReleasesOnlyExcess) {
  constexpr int64_t kReleaseRate = 16_MB;
  constexpr int64_t kBytesAboveLimit = 4_MB;
  ASSERT_OK(SET_FLAG(tcmalloc_background_release_rate_bytes_per_sec, kReleaseRate));
  ASSERT_OK(StartTCMallocBackgroundThread());
  auto se = ScopeExit([] {
    CHECK_OK(SET_FLAG(tcmalloc_background_release_rate_bytes_per_sec, int64_t{0}));
    CHECK_OK(SET_FLAG(TEST_tcmalloc_gc_soft_limit_bytes, int64_t{-1}));
  });
  // Pause the background release, so that only the thread that frees memory can release it.
  tcmalloc::MallocExtension::SetBackgroundReleaseRate(
      tcmalloc::MallocExtension::BytesPerSecond{0});

  auto root = MemTracker::GetRootTracker();
  MemTracker::TEST_SetReleasedMemorySinceGC(0);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_mem_tracker_tcmalloc_gc_release_bytes) = 1_MB;
  std::vector<std::unique_ptr<char[]>> allocs;
  for (int i = 0; i != 8; ++i) {
    allocs.emplace_back(new char[4_MB]);
    VLOG(8) << static_cast<void*>(allocs.back().get());
  }
  auto overhead_before = GetTCMallocPageHeapFreeBytes();
  allocs.clear();
  auto overhead_after = GetTCMallocPageHeapFreeBytes();
  LOG(INFO) << "Overhead before free: " << overhead_before << ", after free: " << overhead_after;
  ASSERT_GT(overhead_after, overhead_before + 16_MB);

  const int64_t soft_limit = GetTCMallocCurrentHeapSizeBytes() - kBytesAboveLimit;
  ASSERT_OK(SET_FLAG(TEST_tcmalloc_gc_soft_limit_bytes, soft_limit));
  // A release can be skipped once, when an earlier release released more than it asked for.
  ASSERT_OK(WaitFor(
      [root, soft_limit] {
        root->Release(1_MB + 1);
        return GetTCMallocCurrentHeapSizeBytes() <= soft_limit;
      },
      10s, "Release puts the heap back under the soft limit"));
  // Free memory beyond what put the heap under the limit is left to the background thread.
  auto overhead_released = GetTCMallocPageHeapFreeBytes();
  LOG(INFO) << "Overhead after release: " << overhead_released;
  ASSERT_GT(overhead_released, overhead_after - 12_MB);
}

TEST(MemTrackerTest, TcMallocBackgroundReleaseAboveSoftLimitInChunks) {
  constexpr int64_t kReleaseRate = 16_MB;
  constexpr int64_t kBytesAboveLimit = 8_MB;
  ASSERT_OK(SET_FLAG(tcmalloc_background_release_rate_bytes_per_sec, kReleaseRate));
  ASSERT_OK(SET_FLAG(tcmalloc_soft_limit_release_chunk_bytes, static_cast<int64_t>(1_MB)));
  ASSERT_OK(StartTCMallocBackgroundThread());
  auto se = ScopeExit([] {
    CHECK_OK(SET_FLAG(tcmalloc_background_release_rate_bytes_per_sec, int64_t{0}));
    CHECK_OK(SET_FLAG(tcmalloc_soft_limit_release_chunk_bytes, static_cast<int64_t>(16_MB)));
    CHECK_OK(SET_FLAG(TEST_tcmalloc_gc_soft_limit_bytes, int64_t{-1}));
  });
  tcmalloc::MallocExtension::SetBackgroundReleaseRate(
      tcmalloc::MallocExtension::BytesPerSecond{0});

  auto root = MemTracker::GetRootTracker();
  MemTracker::TEST_SetReleasedMemorySinceGC(0);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_mem_tracker_tcmalloc_gc_release_bytes) = 1_MB;
  std::vector<std::unique_ptr<char[]>> allocs;
  for (int i = 0; i != 16; ++i) {
    allocs.emplace_back(new char[4_MB]);
    VLOG(8) << static_cast<void*>(allocs.back().get());
  }
  auto overhead_before = GetTCMallocPageHeapFreeBytes();
  allocs.clear();
  auto overhead_after = GetTCMallocPageHeapFreeBytes();
  LOG(INFO) << "Overhead before free: " << overhead_before << ", after free: " << overhead_after;
  ASSERT_GT(overhead_after, overhead_before + 16_MB);

  const int64_t soft_limit = GetTCMallocCurrentHeapSizeBytes() - kBytesAboveLimit;
  ASSERT_OK(SET_FLAG(TEST_tcmalloc_gc_soft_limit_bytes, soft_limit));
  ASSERT_OK(WaitFor(
      [root, soft_limit] {
        root->Release(1_MB + 1);
        return GetTCMallocCurrentHeapSizeBytes() <= soft_limit;
      },
      10s, "Chunked release puts the heap back under the soft limit"));
  // The chunks stop once the heap is under the limit.
  auto overhead_released = GetTCMallocPageHeapFreeBytes();
  LOG(INFO) << "Overhead after release: " << overhead_released;
  ASSERT_GT(overhead_released, overhead_after - 16_MB);
}

TEST(MemTrackerTest, TcMallocSoftLimitReleaseSkipsWhileAnotherRuns) {
  constexpr int64_t kReleaseRate = 16_MB;
  constexpr int64_t kBytesAboveLimit = 8_MB;
  ASSERT_OK(SET_FLAG(tcmalloc_background_release_rate_bytes_per_sec, kReleaseRate));
  ASSERT_OK(SET_FLAG(tcmalloc_soft_limit_release_chunk_bytes, static_cast<int64_t>(1_MB)));
  // Long pauses, so that the first release is still running when the second call comes.
  ASSERT_OK(SET_FLAG(tcmalloc_soft_limit_release_pause_us, int64_t{50'000}));
  ASSERT_OK(StartTCMallocBackgroundThread());
  auto se = ScopeExit([] {
    CHECK_OK(SET_FLAG(tcmalloc_background_release_rate_bytes_per_sec, int64_t{0}));
    CHECK_OK(SET_FLAG(tcmalloc_soft_limit_release_chunk_bytes, static_cast<int64_t>(16_MB)));
    CHECK_OK(SET_FLAG(tcmalloc_soft_limit_release_pause_us, int64_t{200}));
    CHECK_OK(SET_FLAG(TEST_tcmalloc_gc_soft_limit_bytes, int64_t{-1}));
  });
  tcmalloc::MallocExtension::SetBackgroundReleaseRate(
      tcmalloc::MallocExtension::BytesPerSecond{0});

  std::vector<std::unique_ptr<char[]>> allocs;
  for (int i = 0; i != 16; ++i) {
    allocs.emplace_back(new char[4_MB]);
    VLOG(8) << static_cast<void*>(allocs.back().get());
  }
  allocs.clear();
  ASSERT_OK(SET_FLAG(
      TEST_tcmalloc_gc_soft_limit_bytes, GetTCMallocCurrentHeapSizeBytes() - kBytesAboveLimit));

  std::atomic<bool> first_result{false};
  std::thread first([&first_result] { first_result = MemTracker::GcTcmallocIfNeeded(); });
  std::this_thread::sleep_for(20ms);
  const auto second_start = std::chrono::steady_clock::now();
  const bool second_result = MemTracker::GcTcmallocIfNeeded();
  const auto second_time = std::chrono::steady_clock::now() - second_start;
  first.join();
  LOG(INFO) << "Second call took " << ToString(second_time);
  ASSERT_TRUE(first_result);
  ASSERT_FALSE(second_result);
  ASSERT_LT(second_time, 20ms);
}

TEST(MemTrackerTest, TcMallocReleaseInChunks) {
  auto free_memory = [] {
    std::vector<std::unique_ptr<char[]>> allocs;
    for (int i = 0; i != 16; ++i) {
      allocs.emplace_back(new char[4_MB]);
      VLOG(8) << static_cast<void*>(allocs.back().get());
    }
  };

  // Stops when done() says so, after the chunk that made it true.
  free_memory();
  int done_calls = 0;
  auto released = TCMallocReleaseMemoryToSystemInChunksIgnoringRecentDemand(
      64_MB, 4_MB, 0, [&done_calls] { return ++done_calls == 3; });
  LOG(INFO) << "Released " << released << " in " << done_calls << " chunks";
  ASSERT_EQ(done_calls, 3);
  ASSERT_GT(released, 0);
  ASSERT_LE(released, 12_MB + 2_MB);

  // Stops at max_bytes.
  free_memory();
  done_calls = 0;
  released = TCMallocReleaseMemoryToSystemInChunksIgnoringRecentDemand(
      8_MB, 2_MB, 0, [&done_calls] { ++done_calls; return false; });
  LOG(INFO) << "Released " << released << " in " << done_calls + 1 << " chunks";
  ASSERT_EQ(done_calls, 3);
  ASSERT_LE(released, 8_MB + 2_MB);

  // Stops when there is nothing left to release, well before max_bytes.
  free_memory();
  TCMallocReleaseMemoryToSystem(std::numeric_limits<int64_t>::max());
  done_calls = 0;
  released = TCMallocReleaseMemoryToSystemInChunksIgnoringRecentDemand(
      int64_t{1} << 40, 16_MB, 0, [&done_calls] { ++done_calls; return false; });
  LOG(INFO) << "Released " << released << " in " << done_calls + 1 << " chunks";
  ASSERT_LE(done_calls, 10);

  // A chunk size of 0 releases everything in one call.
  free_memory();
  done_calls = 0;
  released = TCMallocReleaseMemoryToSystemInChunksIgnoringRecentDemand(
      64_MB, 0, 0, [&done_calls] { ++done_calls; return false; });
  ASSERT_EQ(done_calls, 0);
  ASSERT_GT(released, 0);
}
#endif

#endif

TEST(MemTrackerTest, UnregisterFromParent) {
  shared_ptr<MemTracker> p = MemTracker::CreateTracker("parent");
  shared_ptr<MemTracker> c = MemTracker::CreateTracker("child", p);

  // Three trackers: root, parent, and child.
  auto all = MemTracker::ListTrackers();
  ASSERT_EQ(3, all.size()) << "All: " << yb::ToString(all);

  c.reset();
  all.clear();

  // Now only two because the child cannot be found from the root, though it is
  // still alive.
  all = MemTracker::ListTrackers();
  ASSERT_EQ(2, all.size());
  ASSERT_TRUE(MemTracker::FindTracker("child", p) == nullptr);

  // We can also recreate the child with the same name without colliding
  // with the old one.
  shared_ptr<MemTracker> c2 = MemTracker::CreateTracker("child", p);
}

// Disabled by default since it only measures overhead but does not test anything.
TEST(MemTrackerTest, DISABLED_Overhead) {
  const size_t kAllocationSize = 100_KB;
  const auto kNumCycles = 3;
  const size_t kNumIters = 100000000;
  const size_t kNumIters2 = kNumIters / 10;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_mem_tracker_update_consumption_interval_us) =
      MonoDelta(3600s).ToMicroseconds();

  auto root = MemTracker::GetRootTracker();
  auto child = MemTracker::CreateTracker("child", root);

  auto old_now = CoarseMonoClock::now();

  for (auto k = 0; k < kNumCycles; ++k) {
    const auto num_iters = kNumIters;
    LOG(INFO) << "Doing " << num_iters << " calls of new[] + delete[]";

    Stopwatch s(Stopwatch::ALL_THREADS);
    s.start();

    for (size_t i = 0; i < num_iters; ++i) {
      auto* c = new char[100_KB];
      if (c) {
        delete[] c;
      }
    }

    s.stop();
    LOG(INFO) << "Elapsed: " << AsString(s.elapsed());
    LOG(INFO) << "Nanos per iteration: " << s.elapsed().wall_millis() * 1000000 / num_iters;
  }
  LOG(INFO) << "";

  for (auto k = 0; k < kNumCycles; ++k) {
    const auto num_iters = kNumIters;
    LOG(INFO) << "Doing " << num_iters << " calls of CoarseMonoClock::now()";

    Stopwatch s(Stopwatch::ALL_THREADS);
    s.start();

    for (size_t i = 0; i < num_iters; ++i) {
      ASSERT_GE(CoarseMonoClock::now(), old_now);
    }

    s.stop();
    LOG(INFO) << "Elapsed: " << AsString(s.elapsed());
    LOG(INFO) << "Nanos per iteration: " << s.elapsed().wall_millis() * 1000000 / num_iters;
  }
  LOG(INFO) << "";

  for (auto k = 0; k < kNumCycles; ++k) {
    const auto num_iters = kNumIters;
    LOG(INFO) << "Doing " << num_iters << " calls of: CoarseMonoClock::now() + new[] + delete[]";

    Stopwatch s(Stopwatch::ALL_THREADS);
    s.start();

    for (size_t i = 0; i < num_iters; ++i) {
      auto now = CoarseMonoClock::now();
      ASSERT_GE(now, old_now);
      auto* c = new char[100_KB];
      if (c) {
        delete[] c;
      }
    }

    s.stop();
    LOG(INFO) << "Elapsed: " << AsString(s.elapsed());
    LOG(INFO) << "Nanos per iteration: " << s.elapsed().wall_millis() * 1000000 / num_iters;
  }
  LOG(INFO) << "";

  for (auto k = 0; k < kNumCycles; ++k) {
    const auto num_iters = kNumIters2;
    LOG(INFO) << "Doing " << num_iters
              << " calls of: new[] + Consume + delete[] + Release";

    Stopwatch s(Stopwatch::ALL_THREADS);
    s.start();

    for (size_t i = 0; i < num_iters; ++i) {
      auto* c = new char[kAllocationSize];
      if (c) {
        child->Consume(kAllocationSize);
        delete[] c;
        child->Release(kAllocationSize);
      }
    }

    s.stop();
    LOG(INFO) << "Elapsed: " << AsString(s.elapsed());
    LOG(INFO) << "Nanos per iteration: " << s.elapsed().wall_millis() * 1000000 / num_iters;
  }
}

TEST(MemTrackerTest, ValidateMemoryLimitToRamRatio_ValidValues) {
  EXPECT_TRUE(internal::ValidateMemoryLimitToRamRatio("test_flag", 0.1));
  EXPECT_TRUE(internal::ValidateMemoryLimitToRamRatio("test_flag", 0.5));
  EXPECT_TRUE(internal::ValidateMemoryLimitToRamRatio("test_flag", 1.0));
  EXPECT_TRUE(internal::ValidateMemoryLimitToRamRatio("test_flag", USE_RECOMMENDED_MEMORY_VALUE));
}

TEST(MemTrackerTest, ValidateMemoryLimitToRamRatio_InvalidValues) {
  EXPECT_FALSE(internal::ValidateMemoryLimitToRamRatio("test_flag", 0.0));  // Boundary: not > 0.
  EXPECT_FALSE(internal::ValidateMemoryLimitToRamRatio("test_flag", -0.1)); // Negative.
  EXPECT_FALSE(internal::ValidateMemoryLimitToRamRatio("test_flag", 1.1));  // Above 1.
  EXPECT_FALSE(internal::ValidateMemoryLimitToRamRatio("test_flag", 2.0));  // Way above.
}

TEST(MemTrackerTest, ValidateMemoryLimitToRamRatio_EdgeCases) {
  // Test near boundaries.
  EXPECT_TRUE(internal::ValidateMemoryLimitToRamRatio("test_flag", 0.0001));  // Just above 0.
  EXPECT_FALSE(internal::ValidateMemoryLimitToRamRatio("test_flag", 1.0001)); // Just above 1.
}

} // namespace yb
