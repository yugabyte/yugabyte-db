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

#include <algorithm>
#include <atomic>
#include <limits>
#include <mutex>
#include <sstream>
#include <utility>

#include <boost/range/algorithm_ext/erase.hpp>

#include "yb/gutil/map-util.h"
#include "yb/gutil/strings/human_readable.h"

#include "yb/tserver/server_main_util.h"

#include "yb/util/debug-util.h"
#include "yb/util/debug/trace_event.h"
#include "yb/util/env.h"
#include "yb/util/flag_validators.h"
#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/memory/memory.h"
#include "yb/util/metrics.h"
#include "yb/util/mutex.h"
#include "yb/util/random_util.h"
#include "yb/util/result.h"
#include "yb/util/size_literals.h"
#include "yb/util/status.h"
#include "yb/util/status_log.h"
#include "yb/util/logging.h"
#include "yb/util/tcmalloc_profile.h"
#include "yb/util/tcmalloc_trace.h"
#include "yb/util/tcmalloc_util.h"
#include "yb/util/tcmalloc_impl_util.h"

using namespace std::literals;
using yb::operator""_MB;

// NOTE: The default here is for tools and tests; the actual defaults
// for the TServer and master processes are set in server_main_util.cc.
DEFINE_NON_RUNTIME_int64(memory_limit_hard_bytes, 0,
    "Maximum amount of memory this daemon should use in bytes. "
    "A value of 0 specifies to instead use a percentage of the total system memory; "
    "see --default_memory_limit_to_ram_ratio for the percentage used. "
    "A value of -1 disables all memory limiting.");
TAG_FLAG(memory_limit_hard_bytes, stable);

// NOTE: The default here is for tools and tests; the actual defaults
// for the TServer and master processes are set in server_main_util.cc.
DEFINE_NON_RUNTIME_double(default_memory_limit_to_ram_ratio, 0.85,
    "The ratio of available RAM to use if --memory_limit_hard_bytes is 0. "
    "The special value " BOOST_PP_STRINGIZE(USE_RECOMMENDED_MEMORY_VALUE)
    " means to instead use a recommended percentage determined "
    "in part by the amount of RAM available.");

DEFINE_NON_RUNTIME_int32(memory_limit_soft_percentage, 85,
             "Percentage of the hard memory limit that this daemon may "
             "consume before memory throttling of writes begins. The greater "
             "the excess, the higher the chance of throttling. In general, a "
             "lower soft limit leads to smoother write latencies but "
             "decreased throughput, and vice versa for a higher soft limit.");
TAG_FLAG(memory_limit_soft_percentage, advanced);

DEFINE_RUNTIME_int32(memory_limit_warn_threshold_percentage, 98,
             "Percentage of the hard memory limit that this daemon may "
             "consume before WARNING level messages are periodically logged.");
TAG_FLAG(memory_limit_warn_threshold_percentage, advanced);

DEFINE_RUNTIME_int32(tcmalloc_max_free_bytes_percentage, 10,
                     "Maximum percentage of the RSS that tcmalloc is allowed to use for "
                     "reserved but unallocated memory.");
TAG_FLAG(tcmalloc_max_free_bytes_percentage, advanced);

DEFINE_NON_RUNTIME_bool(mem_tracker_logging, false,
            "Enable logging of memory tracker consume/release operations");

DEFINE_NON_RUNTIME_bool(mem_tracker_log_stack_trace, false,
            "Enable logging of stack traces on memory tracker consume/release operations. "
            "Only takes effect if mem_tracker_logging is also enabled.");

DEFINE_NON_RUNTIME_int64(mem_tracker_update_consumption_interval_us, 2 * 1000 * 1000,
    "Interval that is used to update memory consumption from external source. "
    "For instance from tcmalloc statistics.");

DEFINE_RUNTIME_double(mem_tracker_external_consumption_accuracy_percentage, 1.0,
    "If mem tracker consumption changed by more than specified percentage of the soft memory limit "
    "since the last update from external source, update it explicitly from that external source to "
    "avoid too much bias.");
TAG_FLAG(mem_tracker_external_consumption_accuracy_percentage, advanced);

DEFINE_RUNTIME_int64(mem_tracker_tcmalloc_gc_release_bytes, -1,
    "When the total amount of memory from calls to Release() since the last GC exceeds "
    "this flag, a new tcmalloc GC will be triggered. This GC will clear the tcmalloc "
    "page heap freelist. A higher value implies less aggressive GC, i.e. higher memory "
    "overhead, but more efficient in terms of runtime.");

DEFINE_NON_RUNTIME_bool(tcmalloc_background_thread, true,
    "Whether yb-master and yb-tserver run Google TCMalloc's background thread, which reclaims "
    "idle per-CPU and transfer caches and releases free page heap memory to the OS at "
    "tcmalloc_background_release_rate_bytes_per_sec. Has no effect without Google TCMalloc.");
TAG_FLAG(tcmalloc_background_thread, advanced);

DEFINE_RUNTIME_int64(tcmalloc_background_release_rate_bytes_per_sec, 16_MB,
    "Rate at which the TCMalloc background thread releases free page heap memory to the OS. "
    "The thread releases memory only while free page heap memory exceeds "
    "tcmalloc_max_free_bytes_percentage of allocated memory. While the thread runs and this is "
    "positive, free memory is released in a burst only when the TCMalloc heap, free pages "
    "included, is above the root soft memory limit. Set to 0 to "
    "release it in bursts instead, from the thread that frees memory or serves a webserver "
    "request, and to restore TCMalloc's default release of free pages on partially released "
    "hugepages; the thread keeps reclaiming idle per-CPU and transfer caches. A burst holds the "
    "TCMalloc page heap lock for ~150 ms per GB released, which blocks every thread that "
    "allocates from the page heap.");
TAG_FLAG(tcmalloc_background_release_rate_bytes_per_sec, advanced);

DEFINE_RUNTIME_int32(tcmalloc_skip_subrelease_short_interval_secs, 60,
    "While the TCMalloc background thread runs, free pages in partially allocated hugepages are "
    "not released if the short-term demand fluctuation seen over this many seconds may need them "
    "again. Lower values return free memory to the OS sooner at the cost of more page faults when "
    "it is reused. 0 disables this check.");
TAG_FLAG(tcmalloc_skip_subrelease_short_interval_secs, advanced);
DEFINE_validator(tcmalloc_skip_subrelease_short_interval_secs, FLAG_RANGE_VALIDATOR(0, 600));

DEFINE_RUNTIME_int32(tcmalloc_skip_subrelease_long_interval_secs, 300,
    "While the TCMalloc background thread runs, free pages in partially allocated hugepages are "
    "not released if the long-term demand trend seen over this many seconds may need them again. "
    "Lower values return free memory to the OS sooner at the cost of more page faults when it is "
    "reused. 0 disables this check.");
TAG_FLAG(tcmalloc_skip_subrelease_long_interval_secs, advanced);
DEFINE_validator(tcmalloc_skip_subrelease_long_interval_secs, FLAG_RANGE_VALIDATOR(0, 600));

DEFINE_test_flag(int64, tcmalloc_gc_soft_limit_bytes, -1,
    "If non-negative, GcTcmallocIfNeeded compares the TCMalloc heap size with this instead of "
    "the root memory tracker's soft limit.");

DECLARE_int64(server_tcmalloc_max_total_thread_cache_bytes);

namespace yb {

// NOTE: this class has been adapted from Impala, so the code style varies
// somewhat from yb.

using std::string;
using std::stringstream;
using std::shared_ptr;
using std::vector;


namespace {

// Total amount of memory from calls to Release() since the last GC. If this
// is greater than mem_tracker_tcmalloc_gc_release_bytes, this will trigger a tcmalloc gc.
Atomic64 released_memory_since_gc;

std::atomic<bool> tcmalloc_background_thread_running{false};

// Serializes changes to the release rate TCMalloc uses, so that it always matches the latest
// tcmalloc_background_release_active and flag value.
std::mutex tcmalloc_background_release_mutex;

// Whether free page heap memory exceeded tcmalloc_max_free_bytes_percentage at the last
// GcTcmallocIfNeeded check. The background thread releases memory only while this is set: if it
// always released, it would take the page heap lock about once a second even in workloads whose
// free memory never reaches the threshold, and those short stalls cost throughput.
bool tcmalloc_background_release_active = false;

void ApplyTCMallocBackgroundReleaseRate() {
  const auto rate = FLAGS_tcmalloc_background_release_rate_bytes_per_sec;
  SetTCMallocBackgroundReleaseRate(tcmalloc_background_release_active ? rate : 0);
  // Releasing extra pages from partially released hugepages makes a background pass much
  // larger than the rate. Without background release, keep TCMalloc's default.
  SetTCMallocReleasePartialAllocPages(ReleasePartialAllocPages(rate <= 0));
}

void UpdateTCMallocBackgroundReleaseRate() {
  if (tcmalloc_background_thread_running.load(std::memory_order_acquire)) {
    std::lock_guard lock(tcmalloc_background_release_mutex);
    ApplyTCMallocBackgroundReleaseRate();
  }
}

void UpdateTCMallocSkipSubreleaseIntervals() {
  if (tcmalloc_background_thread_running.load(std::memory_order_acquire)) {
    SetTCMallocSkipSubreleaseIntervals(
        FLAGS_tcmalloc_skip_subrelease_short_interval_secs,
        FLAGS_tcmalloc_skip_subrelease_long_interval_secs);
  }
}

#if YB_TCMALLOC_ENABLED
void SetTCMallocBackgroundReleaseActive(bool active) {
  std::lock_guard lock(tcmalloc_background_release_mutex);
  if (tcmalloc_background_release_active != active) {
    tcmalloc_background_release_active = active;
    ApplyTCMallocBackgroundReleaseRate();
  }
}

// Root consumption leaves out free page heap bytes by default, so it can't tell whether free
// memory is pushing the process over its limit. The TCMalloc heap size counts them.
bool TCMallocHeapAboveSoftLimit() {
  const auto& root = MemTracker::GetRootTracker();
  if (!root->has_limit()) {
    return false;
  }
  const auto soft_limit = FLAGS_TEST_tcmalloc_gc_soft_limit_bytes >= 0
      ? FLAGS_TEST_tcmalloc_gc_soft_limit_bytes : root->soft_limit();
  return GetTCMallocCurrentHeapSizeBytes() > soft_limit;
}
#endif

DEFINE_validator(default_memory_limit_to_ram_ratio, &::yb::internal::ValidateMemoryLimitToRamRatio);

// Marked as unused because this is not referenced in release mode.
DEFINE_validator(memory_limit_soft_percentage, &::yb::ValidatePercentageFlag);
DEFINE_validator(memory_limit_warn_threshold_percentage, &::yb::ValidatePercentageFlag);

REGISTER_CALLBACK(tcmalloc_background_release_rate_bytes_per_sec,
                  "Update TCMalloc background release rate", &UpdateTCMallocBackgroundReleaseRate);
REGISTER_CALLBACK(tcmalloc_skip_subrelease_short_interval_secs,
                  "Update TCMalloc skip subrelease intervals",
                  &UpdateTCMallocSkipSubreleaseIntervals);
REGISTER_CALLBACK(tcmalloc_skip_subrelease_long_interval_secs,
                  "Update TCMalloc skip subrelease intervals",
                  &UpdateTCMallocSkipSubreleaseIntervals);

std::string CreateMetricName(
    const MemTracker& mem_tracker, std::string metric_name) {
  EscapeMetricNameForPrometheus(&metric_name);
  if (mem_tracker.parent()) {
    return mem_tracker.parent()->metric_name() + "_" + metric_name;
  } else {
    return "mem_tracker";
  }
}

std::string CreateMetricLabel(const MemTracker& mem_tracker) {
  return Format("Memory consumed by $0", mem_tracker.ToString());
}

std::string CreateMetricDescription(const MemTracker& mem_tracker) {
  return CreateMetricLabel(mem_tracker);
}

std::shared_ptr<MemTracker> CreateRootTracker() {
  int64_t limit = FLAGS_memory_limit_hard_bytes;
  if (limit == 0) {
    // If no limit is provided, we'll use
    // - 85% of the RAM for tservers.
    // - 10% of the RAM for masters.
    int64_t total_ram;
    CHECK_OK(Env::Default()->GetTotalRAMBytes(&total_ram));
    DCHECK(FLAGS_default_memory_limit_to_ram_ratio != USE_RECOMMENDED_MEMORY_VALUE);
    limit = total_ram * FLAGS_default_memory_limit_to_ram_ratio;
  }

  ConsumptionFunctor consumption_functor;

  bool log_root_tracker_details = true;
  const char* in_postgres = std::getenv("YB_ENABLED_IN_POSTGRES");
  if (in_postgres != NULL && strcmp(in_postgres, "1") == 0) {
    log_root_tracker_details = VLOG_IS_ON(1);
  }

  #if YB_TCMALLOC_ENABLED
  consumption_functor = &GetTCMallocActualHeapSizeBytes;

  if (FLAGS_mem_tracker_tcmalloc_gc_release_bytes < 0) {
    // Allocate 1% of memory to the tcmalloc page heap freelist.
    // On a 4GB RAM machine, the master gets 10%, so 400MB, so 1% is 4MB.
    // On a 16GB RAM machine, the tserver gets 85%, so 13.6GB, so 1% is 136MB, so cap at 128MB.
    FLAGS_mem_tracker_tcmalloc_gc_release_bytes =
        std::min(static_cast<size_t>(1.0 * limit / 100), 128_MB);
  }

  LOG_IF(INFO, log_root_tracker_details)
      << "Creating root MemTracker with garbage collection threshold "
      << FLAGS_mem_tracker_tcmalloc_gc_release_bytes << " bytes";
#endif

  LOG_IF(INFO, log_root_tracker_details) << "Root memory limit is " << limit;
  return std::make_shared<MemTracker>(
      limit, "root", std::move(consumption_functor), nullptr /* parent */, AddToParent::kFalse,
      CreateMetrics::kFalse, std::string() /* metric_name */, IsRootTracker::kTrue);
}

} // namespace

class MemTracker::TrackerMetrics {
 public:
  explicit TrackerMetrics(const MetricEntityPtr& metric_entity)
      : metric_entity_(metric_entity) {
  }

  void Init(const MemTracker& mem_tracker) {
    // The GaugePrototype object is owned by the AtomicGauge and is also shared with
    // MetricsAggregator or PrometheusWriter when the metric is being aggregated.
    metric_ = metric_entity_->FindOrCreateMetric<AtomicGauge<int64_t>>(
        std::shared_ptr<GaugePrototype<int64_t>>(new OwningGaugePrototype<int64_t>(
            metric_entity_->prototype().name(), mem_tracker.metric_name(),
            CreateMetricLabel(mem_tracker), MetricUnit::kBytes,
            CreateMetricDescription(mem_tracker), yb::MetricLevel::kInfo)),
        static_cast<int64_t>(0));
    // Consumption could be changed when gauge is created, so set it separately.
    metric_->set_value(mem_tracker.consumption());
  }

  TrackerMetrics(TrackerMetrics&) = delete;
  void operator=(const TrackerMetrics&) = delete;

  ~TrackerMetrics() {
    metric_entity_->RemoveFromMetricMap(metric_->prototype());
  }

  MetricEntityPtr metric_entity_;
  scoped_refptr<AtomicGauge<int64_t>> metric_;
};

void MemTracker::PrintTCMallocConfigs() {
#if YB_GOOGLE_TCMALLOC
  LOG(INFO) << "TCMalloc per cpu caches active: "
            << tcmalloc::MallocExtension::PerCpuCachesActive();
  LOG(INFO) << "TCMalloc max per cpu cache size: "
            << tcmalloc::MallocExtension::GetMaxPerCpuCacheSize();
  LOG(INFO) << "TCMalloc max total thread cache bytes: "
            << tcmalloc::MallocExtension::GetMaxTotalThreadCacheBytes();
#endif  // YB_GOOGLE_TCMALLOC
}

void MemTracker::ConfigureTCMalloc() {
  ::yb::ConfigureTCMalloc(MemTracker::GetRootTracker()->limit());
  RegisterTCMallocTraceHooks();
}

Status MemTracker::StartTCMallocBackgroundThread() {
  if (!FLAGS_tcmalloc_background_thread) {
    return Status::OK();
  }
  if (!VERIFY_RESULT(::yb::StartTCMallocBackgroundThread())) {
    return Status::OK();
  }
  tcmalloc_background_thread_running.store(true, std::memory_order_release);
  UpdateTCMallocBackgroundReleaseRate();
  UpdateTCMallocSkipSubreleaseIntervals();
  LOG(INFO) << "Started TCMalloc background thread, release rate "
            << FLAGS_tcmalloc_background_release_rate_bytes_per_sec
            << " bytes/s, skip subrelease intervals "
            << FLAGS_tcmalloc_skip_subrelease_short_interval_secs << "s/"
            << FLAGS_tcmalloc_skip_subrelease_long_interval_secs << "s";
  return Status::OK();
}

shared_ptr<MemTracker> MemTracker::CreateTracker(int64_t byte_limit,
                                                 const string& id,
                                                 const std::string& metric_name,
                                                 ConsumptionFunctor consumption_functor,
                                                 const shared_ptr<MemTracker>& parent,
                                                 AddToParent add_to_parent,
                                                 CreateMetrics create_metrics) {
  shared_ptr<MemTracker> real_parent = parent ? parent : GetRootTracker();
  return real_parent->CreateChild(
      byte_limit, id, std::move(consumption_functor), MayExist::kFalse, add_to_parent,
          create_metrics, metric_name);
}

std::shared_ptr<MemTracker> MemTracker::InsertChildUnlocked(
  const std::string& id, std::shared_ptr<MemTracker> child) {
  auto [iter, inserted] = child_trackers_.emplace(id, child);
  if (inserted) {
    return child;
  }
  auto& tracker_weak_ptr = iter->second;
  auto existing = tracker_weak_ptr.lock();
  if (existing) {
    LOG(DFATAL) << Format("Duplicate memory tracker (id $0) on parent $1", id, ToString());
    return existing;
  }
  tracker_weak_ptr = child;
  return child;
}

shared_ptr<MemTracker> MemTracker::CreateChild(int64_t byte_limit,
                                               const string& id,
                                               ConsumptionFunctor consumption_functor,
                                               MayExist may_exist,
                                               AddToParent add_to_parent,
                                               CreateMetrics create_metrics,
                                               const std::string& metric_name) {
  auto create_mem_tracker = [&] {
    return std::make_shared<MemTracker>(
        byte_limit, id, std::move(consumption_functor), shared_from_this(),
        add_to_parent, create_metrics, metric_name, IsRootTracker::kFalse);
  };
  if (!may_exist) {
    // Create mem-tracker before locking to avoid recursive mutex acquisition through the following
    // stack for untracked memory tracker creation:
    // MemTracker::CreateTracker -> GetRootTracker()->CreateChild -> MemTracker::MemTracker() -> ...
    // -> MemTracker::DoUpdateConsumption() -> MemTracker::GetUntrackedMemory() ->
    // MemTracker::GetTrackedMemory() -> GetRootTracker()->ListChildren()
    auto child = create_mem_tracker();
    std::lock_guard lock(child_trackers_mutex_);
    return InsertChildUnlocked(id, std::move(child));
  }
  std::lock_guard lock(child_trackers_mutex_);
  auto existing = FindChildUnlocked(id);
  if (existing) {
    return existing;
  }
  return InsertChildUnlocked(id, create_mem_tracker());
}

MemTracker::MemTracker(int64_t byte_limit, const string& id,
                       ConsumptionFunctor consumption_functor, std::shared_ptr<MemTracker> parent,
                       AddToParent add_to_parent, CreateMetrics create_metrics,
                       const std::string& metric_name, IsRootTracker is_root_tracker)
    : limit_(byte_limit),
      soft_limit_(limit_ == -1 ? -1 : (limit_ * FLAGS_memory_limit_soft_percentage) / 100),
      id_(id),
      consumption_functor_(std::move(consumption_functor)),
      descr_(Format("memory consumption for $0", id)),
      parent_(std::move(parent)),
      enable_logging_(FLAGS_mem_tracker_logging),
      log_stack_(FLAGS_mem_tracker_log_stack_trace),
      add_to_parent_(add_to_parent),
      metric_name_(CreateMetricName(*this, metric_name)),
      is_root_tracker_(is_root_tracker) {
  VLOG(1) << "Creating tracker " << ToString();
  MaybeUpdateConsumption();

  all_trackers_.push_back(this);
  if (has_limit()) {
    limit_trackers_.push_back(this);
  }
  if (parent_ && add_to_parent) {
    all_trackers_.insert(
        all_trackers_.end(), parent_->all_trackers_.begin(), parent_->all_trackers_.end());
    limit_trackers_.insert(
        limit_trackers_.end(), parent_->limit_trackers_.begin(), parent_->limit_trackers_.end());
  }

  if (create_metrics) {
    for (MemTracker* tracker = this; tracker; tracker = tracker->parent().get()) {
      if (tracker->metric_entity()) {
        metrics_ = std::make_unique<TrackerMetrics>(tracker->metric_entity());
        metrics_->Init(*this);
        break;
      }
    }
  }
}

MemTracker::~MemTracker() {
  VLOG(1) << "Destroying tracker " << ToString();
  if (parent_) {
    if (add_to_parent_) {
      parent_->Release(consumption());
    }
  }
}

void MemTracker::UnregisterFromParent() {
  DCHECK(parent_);
  parent_->UnregisterChild(id_);
}

void MemTracker::UnregisterChild(const std::string& id) {
  std::lock_guard lock(child_trackers_mutex_);
  VLOG(1) << "Unregistering child tracker " << id << " from " << id_;
  child_trackers_.erase(id);
}

string MemTracker::ToString() const {
  string s;
  const MemTracker* tracker = this;
  while (tracker) {
    if (s != "") {
      s += "->";
    }
    s += tracker->id();
    tracker = tracker->parent_.get();
  }
  return s;
}

MemTrackerPtr MemTracker::FindTracker(const std::string& id,
                                      const MemTrackerPtr& parent) {
  shared_ptr<MemTracker> real_parent = parent ? parent : GetRootTracker();
  return real_parent->FindChild(id);
}

MemTrackerPtr MemTracker::FindChild(const std::string& id) {
  std::lock_guard lock(child_trackers_mutex_);
  return FindChildUnlocked(id);
}

MemTrackerPtr MemTracker::FindChildUnlocked(const std::string& id) {
  auto it = child_trackers_.find(id);
  if (it != child_trackers_.end()) {
    auto result = it->second.lock();
    if (!result) {
      child_trackers_.erase(it);
    }
    return result;
  }
  return MemTrackerPtr();
}

shared_ptr<MemTracker> MemTracker::FindOrCreateTracker(int64_t byte_limit,
                                                       const string& id,
                                                       const std::string& metric_name,
                                                       const shared_ptr<MemTracker>& parent,
                                                       AddToParent add_to_parent,
                                                       CreateMetrics create_metrics) {
  shared_ptr<MemTracker> real_parent = parent ? parent : GetRootTracker();
  return real_parent->CreateChild(
      byte_limit, id, ConsumptionFunctor(), MayExist::kTrue, add_to_parent,
          create_metrics, metric_name);
}

std::vector<MemTrackerPtr> MemTracker::ListChildren() {
  std::vector<MemTrackerPtr> result;
  ListDescendantTrackers(&result, OnlyChildren::kTrue);
  return result;
}

void MemTracker::ListDescendantTrackers(
    std::vector<MemTrackerPtr>* out, OnlyChildren only_children) {
  size_t begin = out->size();
  {
    std::lock_guard lock(child_trackers_mutex_);
    for (auto it = child_trackers_.begin(); it != child_trackers_.end();) {
      auto child = it->second.lock();
      if (child) {
        out->push_back(std::move(child));
        ++it;
      } else {
        it = child_trackers_.erase(it);
      }
    }
  }
  if (!only_children) {
    size_t end = out->size();
    for (size_t i = begin; i != end; ++i) {
      (*out)[i]->ListDescendantTrackers(out);
    }
  }
}

std::vector<MemTrackerPtr> MemTracker::ListTrackers() {
  std::vector<MemTrackerPtr> result;
  auto root = GetRootTracker();
  result.push_back(root);
  root->ListDescendantTrackers(&result);
  return result;
}

bool MemTracker::ShouldForceUpdateConsumption() const {
  // If we try to include current time vs next_consumption_update_ check here, it cases +10%
  // latency overhead for TryConsume/Consume functions due to twice calling
  // CoarseMonoClock::now() - once in MaybeUpdateConsumption > ShouldUpdateConsumption and another
  // time in TryIncrement/Increment.
  // Removing this duplicity inside TryConsume/Consume is non-trivial because we want first to try
  // to update consumption based on external source if time permits and then proceed with other
  // checks.
  if (soft_limit_ <= 0) {
    return false;
  }
  const auto value = consumption_.current_value();
  return value > consumption_upper_bound_for_update_.load(std::memory_order_acquire) ||
         value < consumption_lower_bound_for_update_.load(std::memory_order_acquire);
}

void MemTracker::DoUpdateConsumption() {
  const auto now = CoarseMonoClock::now();
  next_consumption_update_ =
      now + std::chrono::microseconds(FLAGS_mem_tracker_update_consumption_interval_us);
  auto value = consumption_functor_();
  VLOG(1) << "Setting consumption of tracker " << id_ << " from " << consumption_.current_value()
          << " to " << value << " from consumption functor";
  consumption_.set_value(value);
  if (soft_limit_ > 0) {
    const int64_t accuracy_bytes =
        FLAGS_mem_tracker_external_consumption_accuracy_percentage / 100 * soft_limit_;
    consumption_lower_bound_for_update_.store(
        std::max<int64_t>(0, value - accuracy_bytes), std::memory_order_release);
    consumption_upper_bound_for_update_.store(value + accuracy_bytes, std::memory_order_release);
  }
  if (metrics_) {
    metrics_->metric_->set_value(value);
  }
}

bool MemTracker::MaybeUpdateConsumption(bool force) {
  if (poll_children_consumption_functors_) {
    poll_children_consumption_functors_();
  }

  if (!consumption_functor_) {
    return false;
  }

  auto now = CoarseMonoClock::now();
  if (force || now > next_consumption_update_ || ShouldForceUpdateConsumption()) {
    DoUpdateConsumption();
    return true;
  }
  return false;
}

void MemTracker::IncrementMetricBy(int64_t amount) {
  if (metrics_) {
    metrics_->metric_->IncrementBy(amount);
  }
}

void MemTracker::IncrementBy(int64_t amount) {
  consumption_.IncrementBy(amount);
  if (consumption_functor_ && ShouldForceUpdateConsumption()) {
    DoUpdateConsumption();
    return;
  }
  IncrementMetricBy(amount);
}

bool MemTracker::TryIncrementBy(int64_t amount) {
  if (!consumption_.TryIncrementBy(amount, limit_)) {
    return false;
  }
  if (consumption_functor_ && ShouldForceUpdateConsumption()) {
    DoUpdateConsumption();
    consumption_.IncrementBy(amount);
  }
  IncrementMetricBy(amount);
  return true;
}

void MemTracker::Consume(int64_t bytes) {
  if (bytes < 0) {
    Release(-bytes);
    return;
  }
  if (bytes == 0) {
    return;
  }
  if (PREDICT_FALSE(enable_logging_)) {
    LogUpdate(true, bytes);
  }
  for (auto& tracker : all_trackers_) {
    if (!tracker->MaybeUpdateConsumption()) {
      tracker->IncrementBy(bytes);
      DCHECK_GE(tracker->consumption_.current_value(), 0);
    }
  }
}

bool MemTracker::TryConsume(int64_t bytes, MemTracker** blocking_mem_tracker) {
  if (bytes <= 0) {
    return true;
  }
  if (PREDICT_FALSE(enable_logging_)) {
    LogUpdate(true, bytes);
  }

  ssize_t i = 0;
  // Walk the tracker tree top-down, to avoid expanding a limit on a child whose parent
  // won't accommodate the change.
  for (i = all_trackers_.size() - 1; i >= 0; --i) {
    MemTracker *tracker = all_trackers_[i];
    tracker->MaybeUpdateConsumption();
    if (tracker->limit_ < 0) {
      tracker->IncrementBy(bytes);
    } else {
      if (!tracker->TryIncrementBy(bytes)) {
        // One of the trackers failed, attempt to GC memory or expand our limit. If that
        // succeeds, TryUpdate() again. Bail if either fails.
        if (tracker->GcMemory(tracker->limit_ - bytes)) {
          break;
        }
        if (!tracker->TryIncrementBy(bytes)) {
          break;
        }
      }
    }
  }
  // Everyone succeeded, return.
  if (i == -1) {
    return true;
  }

  // Someone failed, roll back the ones that succeeded.
  // TODO: this doesn't roll it back completely since the max values for
  // the updated trackers aren't decremented. The max values are only used
  // for error reporting so this is probably okay. Rolling those back is
  // pretty hard; we'd need something like 2PC.
  //
  // TODO: This might leave us with an allocated resource that we can't use. Do we need
  // to adjust the consumption of the query tracker to stop the resource from never
  // getting used by a subsequent TryConsume()?
  for (ssize_t j = all_trackers_.size(); --j > i;) {
    all_trackers_[j]->IncrementBy(-bytes);
  }
  if (blocking_mem_tracker) {
    *blocking_mem_tracker = all_trackers_[i];
  }

  return false;
}

void MemTracker::Release(int64_t bytes) {
  if (bytes < 0) {
    Consume(-bytes);
    return;
  }
  if (bytes == 0) {
    return;
  }

  bool do_force_update_consumption = false;
  if (PREDICT_FALSE(base::subtle::Barrier_AtomicIncrement(&released_memory_since_gc, bytes) >
                    FLAGS_mem_tracker_tcmalloc_gc_release_bytes)) {
    // Force updating consumption to reflect real consumption if GC happened.
    do_force_update_consumption = GcTcmallocIfNeeded();
  }

  if (PREDICT_FALSE(enable_logging_)) {
    LogUpdate(false, bytes);
  }

  for (auto& tracker : all_trackers_) {
    if (!tracker->MaybeUpdateConsumption(do_force_update_consumption)) {
      tracker->IncrementBy(-bytes);
      // If a UDF calls FunctionContext::TrackAllocation() but allocates less than the
      // reported amount, the subsequent call to FunctionContext::Free() may cause the
      // process mem tracker to go negative until it is synced back to the tcmalloc
      // metric. Don't blow up in this case. (Note that this doesn't affect non-process
      // trackers since we can enforce that the reported memory usage is internally
      // consistent.)
      DCHECK_GE(tracker->consumption_.current_value(), 0) << "Tracker: " << tracker->ToString();
    }
  }
}

bool MemTracker::AnyLimitExceeded() {
  for (const auto& tracker : limit_trackers_) {
    if (tracker->LimitExceeded()) {
      return true;
    }
  }
  return false;
}

bool MemTracker::LimitExceeded() {
  if (PREDICT_FALSE(CheckLimitExceeded())) {
    return GcMemory(limit_);
  }
  return false;
}

SoftLimitExceededResult MemTracker::SoftLimitExceeded(double* score) {
  int64_t usage = consumption();
  // If we have exceed the hard limit, we can skip the soft limit calculations.
  if (!LimitExceeded()) {
    // No soft limit defined.
    if (!has_limit() || limit_ == soft_limit_) {
      return SoftLimitExceededResult::NotExceeded();
    }

    // Are we under the soft limit threshold?
    if (usage < soft_limit_) {
      return SoftLimitExceededResult::NotExceeded();
    }

    // We're over the threshold; were we randomly chosen to be over the soft limit?
    if (*score == 0.0) {
      *score = RandomUniformReal<double>();
    }
    if (usage + (limit_ - soft_limit_) * *score <= limit_) {
      return SoftLimitExceededResult::NotExceeded();
    }

    if (!GcMemory(soft_limit_)) {
      // We were able to GC enough to be below the soft memory limit.
      return SoftLimitExceededResult::NotExceeded();
    }
  }

  // Soft limit exceeded.
  // Dump heap snapshot for debugging if this is the root tracker (and we have not dumped recently).
  if (IsRoot()) {
    if (DumpHeapSnapshotUnlessThrottled()) {
      DumpMemoryUsage();
    }
  }
  return SoftLimitExceededResult {
    .tracker_path = ToString(),
    .exceeded = true,
    .current_capacity_pct = usage * 100.0 / limit()
  };
}

SoftLimitExceededResult MemTracker::AnySoftLimitExceeded(double* score) {
  for (MemTracker* t : limit_trackers_) {
    auto result = t->SoftLimitExceeded(score);
    if (result.exceeded) {
      return result;
    }
  }
  return SoftLimitExceededResult::NotExceeded();
}

int64_t MemTracker::SpareCapacity() const {
  int64_t result = std::numeric_limits<int64_t>::max();
  for (const auto& tracker : limit_trackers_) {
    int64_t mem_left = tracker->limit() - tracker->consumption();
    result = std::min(result, mem_left);
  }
  return result;
}

bool MemTracker::GcMemory(int64_t max_consumption) {
  if (max_consumption < 0) {
    // Impossible to GC enough memory to reach the goal.
    return true;
  }

  {
    int64_t current_consumption = GetUpdatedConsumption();
    // Check if someone gc'd before us
    if (current_consumption <= max_consumption) {
      return false;
    }

    // Create vector of alive garbage collectors. Also remove stale garbage collectors.
    GarbageCollectorsContainer<std::shared_ptr<GarbageCollector>> collectors;
    {
      std::lock_guard l(gc_mutex_);
      collectors.reserve(gcs_.size());
      boost::remove_erase_if(
          gcs_,
          [&collectors](const std::weak_ptr<GarbageCollector>& gc_weak) {
              auto gc = gc_weak.lock();
              if (!gc) {
                return true;
              }
              collectors.push_back(std::move(gc));
              return false;
          });
    }

    // Try to free up some memory
    for (const auto& gc : collectors) {
      gc->CollectGarbage(current_consumption - max_consumption);
      current_consumption = GetUpdatedConsumption();
      if (current_consumption <= max_consumption) {
        break;
      }
    }
  }

  int64_t current_consumption = GetUpdatedConsumption();
  if (current_consumption > max_consumption) {
    std::vector<MemTrackerPtr> children;
    {
      std::lock_guard lock(child_trackers_mutex_);
      children.reserve(child_trackers_.size());
      std::erase_if(child_trackers_, [&children](const auto& item) {
        auto child = item.second.lock();
        if (!child) {
          return true;
        }
        children.push_back(std::move(child));
        return false;
      });
    }

    for (const auto& child : children) {
      bool did_gc = child->GcMemory(max_consumption - current_consumption + child->consumption());
      if (did_gc) {
        current_consumption = GetUpdatedConsumption();
        if (current_consumption <= max_consumption) {
          return false;
        }
      }
    }
  }

  return consumption() > max_consumption;
}

bool MemTracker::GcTcmallocIfNeeded() {
#ifdef YB_TCMALLOC_ENABLED
  released_memory_since_gc = 0;
  TRACE_EVENT0("process", "MemTracker::GcTcmallocIfNeeded");

  // Number of bytes in the 'NORMAL' free list (i.e reserved by tcmalloc but
  // not in use).
  int64_t bytes_overhead = GetTCMallocPageHeapFreeBytes();
  // Bytes allocated by the application.
  int64_t bytes_used = GetTCMallocCurrentAllocatedBytes();

  int64_t max_overhead = bytes_used * FLAGS_tcmalloc_max_free_bytes_percentage / 100.0;
  int64_t extra = bytes_overhead - max_overhead;
  if (tcmalloc_background_thread_running.load(std::memory_order_acquire) &&
      FLAGS_tcmalloc_background_release_rate_bytes_per_sec > 0) {
    // A burst release holds the page heap lock throughout and stalls every thread that allocates
    // from the page heap, so leave the release to the background thread unless memory is short.
    if (extra <= 0 || !TCMallocHeapAboveSoftLimit()) {
      SetTCMallocBackgroundReleaseActive(extra > 0);
      return false;
    }
    SetTCMallocBackgroundReleaseActive(false);
  }
  if (extra <= 0) {
    return false;
  }
  // Release in one call. Releasing in small steps does not let other threads in, because the page
  // heap lock is not fair: this thread usually takes it back before a waiting thread wakes up.
  // When TCMalloc's skip-subrelease check holds the free memory back, each step would also repeat
  // that check under the lock, once per MiB of extra, while releasing nothing.
  TCMallocReleaseMemoryToSystem(extra);
  return true;
#else
  return false;
#endif  // YB_TCMALLOC_ENABLED
}

string MemTracker::LogUsage(const string& prefix, int64_t usage_threshold, int indent) const {
  stringstream ss;
  ss << prefix << std::string(indent, ' ') << id_ << ":";
  if (CheckLimitExceeded()) {
    ss << " memory limit exceeded.";
  }
  if (limit_ > 0) {
    ss << " Limit=" << HumanReadableNumBytes::ToString(limit_);
  }
  ss << " Consumption=" << HumanReadableNumBytes::ToString(consumption());

  stringstream prefix_ss;
  prefix_ss << prefix << "  ";
  string new_prefix = prefix_ss.str();
  std::lock_guard lock(child_trackers_mutex_);
  for (const auto& p : child_trackers_) {
    auto child = p.second.lock();
    if (child && child->consumption() >= usage_threshold) {
      ss << std::endl;
      ss << child->LogUsage(prefix, usage_threshold, indent + 2);
    }
  }
  return ss.str();
}

void MemTracker::LogMemoryLimits() const {
  LOG(INFO) << Format("MemTracker: hard memory limit is $0 GB",
                      FixedPoint(static_cast<float>(limit_) / (1024.0 * 1024.0 * 1024.0), 6));
  LOG(INFO) << Format("MemTracker: soft memory limit is $0 GB",
                      FixedPoint(static_cast<float>(soft_limit_) / (1024.0 * 1024.0 * 1024.0), 6));
}

void MemTracker::LogUpdate(bool is_consume, int64_t bytes) const {
  stringstream ss;
  ss << id_ << " " << (is_consume ? "Consume: " : "Release: ") << bytes
     << " Consumption: " << consumption() << " Limit: " << limit_;
  if (log_stack_) {
    ss << std::endl << GetStackTrace();
  }
  LOG(ERROR) << ss.str();
}

const shared_ptr<MemTracker>& MemTracker::GetRootTracker() {
  static auto root_tracker = CreateRootTracker();
  return root_tracker;
}

uint64_t MemTracker::GetTrackedMemory() {
  uint64_t tracked_memory = 0;
  for (const auto& child_tracker : GetRootTracker()->ListChildren()) {
    if (!child_tracker->id().starts_with(kTCMallocTrackerNamePrefix) &&
        child_tracker->id() != kUntrackedTrackerName) {
      tracked_memory += child_tracker->consumption();
    }
  }
  return tracked_memory;
}

uint64_t MemTracker::GetUntrackedMemory() {
  #if YB_TCMALLOC_ENABLED
  // generic.current_allocated_bytes = root - tcmalloc
  return ::yb::GetTCMallocProperty("generic.current_allocated_bytes") - GetTrackedMemory();
  #endif
  return 0;
}

void MemTracker::SetMetricEntity(const MetricEntityPtr& metric_entity) {
  if (metrics_) {
    LOG_IF(DFATAL, metric_entity->id() != metrics_->metric_entity_->id())
        << "SetMetricEntity (" << metric_entity->id() << ") while "
        << ToString() << " already has a different metric entity "
        << metrics_->metric_entity_->id();
    return;
  }
  auto metrics = std::make_unique<TrackerMetrics>(metric_entity);
  metrics->Init(*this);
  metrics_ = std::move(metrics);
}

void MemTracker::TEST_SetReleasedMemorySinceGC(int64_t value) {
  released_memory_since_gc = value;
}

scoped_refptr<MetricEntity> MemTracker::metric_entity() const {
  return metrics_ ? metrics_->metric_entity_ : nullptr;
}

const MemTrackerData& CollectMemTrackerData(const MemTrackerPtr& tracker, int depth,
                                            std::vector<MemTrackerData>* output) {
  size_t idx = output->size();
  output->push_back({tracker, depth, 0});

  auto children = tracker->ListChildren();
  std::sort(children.begin(), children.end(), [](const auto& lhs, const auto& rhs) {
    return lhs->id() < rhs->id();
  });

  for (const auto& child : children) {
    const auto& child_data = CollectMemTrackerData(child, depth + 1, output);
    (*output)[idx].consumption_excluded_from_ancestors +=
        child_data.consumption_excluded_from_ancestors;
    if (!child_data.tracker->add_to_parent()) {
      (*output)[idx].consumption_excluded_from_ancestors += child_data.tracker->consumption();
    }
  }

  return (*output)[idx];
}

namespace {

void DumpMemTrackerData(const MemTrackerData& data, std::ostream& out) {
  const auto& tracker = data.tracker;
  const std::string current_consumption_str =
      HumanReadableNumBytes::ToString(tracker->consumption());
  out << std::string(data.depth, ' ') << tracker->id() << ": ";
  if (data.consumption_excluded_from_ancestors && !data.tracker->HasExternalSource()) {
    const auto full_consumption_str = HumanReadableNumBytes::ToString(
        tracker->consumption() + data.consumption_excluded_from_ancestors);
    out << current_consumption_str << " (" << full_consumption_str << ")";
  } else {
    out << current_consumption_str;
  }
}

void DumpMemTrackers() {
  LOG(INFO) << "Mem trackers:";
  std::vector<MemTrackerData> trackers;
  CollectMemTrackerData(MemTracker::GetRootTracker(), 0, &trackers);
  for (const auto& data : trackers) {
    DumpMemTrackerData(data, LOG(INFO));
  }
}

} // namespace

void DumpMemoryUsage() {
  auto tcmalloc_stats = TcMallocStats();
  if (!tcmalloc_stats.empty()) {
    LOG(INFO) << "TCMalloc stats: \n" << tcmalloc_stats;
  }
  DumpMemTrackers();
}

bool CheckMemoryPressureWithLogging(
    const MemTrackerPtr& mem_tracker, double score, const char* error_prefix) {
  const auto soft_limit_exceeded_result = mem_tracker->AnySoftLimitExceeded(&score);
  if (!soft_limit_exceeded_result.exceeded) {
    return true;
  }

  const std::string msg = Format(
      "Soft memory limit exceeded for $0 (at $1% of capacity), score: $2",
      soft_limit_exceeded_result.tracker_path,
      FixedPoint(soft_limit_exceeded_result.current_capacity_pct, 2), FixedPoint(score, 2));
  if (soft_limit_exceeded_result.current_capacity_pct >=
      FLAGS_memory_limit_warn_threshold_percentage) {
    YB_LOG_EVERY_N_SECS(WARNING, 1) << error_prefix << msg;
  } else {
    YB_LOG_EVERY_N_SECS(INFO, 1) << error_prefix << msg;
  }

  return false;
}

void MonotonicThreadSafeScopedTrackedConsumption::Init(MemTrackerPtr tracker, int64_t to_consume) {
  DCHECK(!tracker_);
  DCHECK(tracker);
  tracker_ = std::move(tracker);
  consumption_.store(to_consume, std::memory_order_release);
  tracker_->Consume(to_consume);
}

void MonotonicThreadSafeScopedTrackedConsumption::UpdateMonotonic(size_t new_bytes) {
  if (!tracker_) {
    return;
  }
  const auto value = new_bytes;
  // Optimistic check: avoid taking the lock if there's nothing to do. A racing thread that
  // sees a smaller current value will retry under the lock.
  if (value <= consumption()) {
    return;
  }
  std::lock_guard lock(mutex_);
  const auto current = consumption();
  if (value <= current) {
    return;
  }
  tracker_->Consume(value - current);
  consumption_.store(value, std::memory_order_release);
}

namespace internal {

bool ValidateMemoryLimitToRamRatio(const char* flag_name, double value) {
  if (value == USE_RECOMMENDED_MEMORY_VALUE) {
    return true;  // Special sentinel value is allowed.
  }
  if (value <= 0.0 || value > 1.0) {
    LOG_FLAG_VALIDATION_ERROR(flag_name, value)
      << "Must be in the range (0, 1] or "
      << USE_RECOMMENDED_MEMORY_VALUE << ".";
    return false;
  }
  return true;
}

} // namespace internal

} // namespace yb
