#ifdef YB_GOOGLE_TCMALLOC
#include "yb/util/mem_tracker.h"
#include "yb/util/tcmalloc_profile.h"
#include "yb/util/tcmalloc_util.h"

static std::string getTCMallocStatsToPrintOnCron() {
  auto heap_snapshot_result = GetAggregateAndSortHeapSnapshot(
    yb::SampleOrder::kEstimatedBytes,
    yb::HeapSnapshotType::kCurrentHeap,
    yb::SampleFilter::kAllSamples,
    "\n");

  std::string output = "";

  int64_t total_estimated_bytes = 0;

  if (!heap_snapshot_result.ok()) {
    output += "Failed to get heap snapshot: ";
    output += heap_snapshot_result.status().ToString();
    output += "\n";
    return output;
  }

  const std::vector<yb::Sample> samples = heap_snapshot_result.get();

  // This output is consisten with the tserver tcmalloc output yb::Format.
  output += yb::Format("Dumping all the stacks from heap snapshot. Actual heap usage (excluding "
    "TCMalloc internals): $0", yb::GetTCMallocCurrentAllocatedBytes());
  output += yb::Format("\n");
  for (const auto &sample : samples) {
    output += yb::Format(
        "Estimated bytes: $0 ($1KB) , estimated count: $2, sampled bytes: $3, sampled count: $4, stack: $5",
        std::to_string(sample.second.estimated_bytes.value_or(0)),
        std::to_string(sample.second.estimated_bytes.value_or(0)/1024.0),
        std::to_string(sample.second.estimated_count.value_or(0)),
        std::to_string(sample.second.sampled_allocated_bytes),
        std::to_string(sample.second.sampled_count),
        sample.first);
    if (sample.second.estimated_bytes.value_or(0)) {
      int64_t estimated_bytes = sample.second.estimated_bytes.value_or(0);
      total_estimated_bytes += estimated_bytes;
    }
    output += yb::Format("\n");
  }

  output += yb::Format("Total estimated bytes: $0 ($1KB)",
    total_estimated_bytes, std::to_string(total_estimated_bytes/1024.0));
  output += yb::Format("\n");
  return output;

  output += "Start printing the stats for current iteration in a CRON THREAD \n\n";

  for (const auto& sample : samples) {
      output += "Sample: ";
      output += sample.first;
      output += "sampled_allocated_bytes: ";
      output += std::to_string(sample.second.sampled_allocated_bytes);
      output += "\n";
      output += "sampled_count: ";
      output += std::to_string(sample.second.sampled_count);
      output += "\n";
      output += "estimated_count: ";
      output += std::to_string(sample.second.estimated_count.value_or(0));
      output += "\n";
      if (sample.second.estimated_bytes.value_or(0)) {
        int64_t estimated_bytes = sample.second.estimated_bytes.value_or(0);
        total_estimated_bytes += estimated_bytes;
        long double est_kb = estimated_bytes/1024.0;
        long double est_mb = est_kb/1024.0;
        output += "estimated_bytes: ";
        output += std::to_string(est_kb);
        output += "KB (";
        output += std::to_string(est_mb);
        output += "MB)";
        output += "\n\n";
      }
  }

  output += "Total estimated bytes: ";
  output += std::to_string(total_estimated_bytes);
  output += "KB\n";

  output += "End of printing the stacks for current iteration IN A CRON THREAD \n\n";

  return output;
}
#endif // YB_GOOGLE_TCMALLOC

#ifdef YB_COVERAGE
#include "yb/common/llvm_profile_hook.h"
#endif

extern "C" {
int odyssey_main(int argc, char *argv[]);
#ifdef YB_COVERAGE
int __llvm_profile_write_file(void);
void __llvm_profile_reset_counters(void);

void yb_coverage_write_and_reset(void)
{
  __llvm_profile_write_file();
  __llvm_profile_reset_counters();
  yb_llvm_profile_write_and_reset_libraries();
}
#endif // YB_COVERAGE
#ifdef YB_GOOGLE_TCMALLOC
char *getTCMallocStats()
{
  std::string s2 = getTCMallocStatsToPrintOnCron();
  char *c2 = (char *)malloc(s2.size() + 1);
  strcpy(c2, s2.c_str());
  return c2;
}

void setTCMallocSamplePeriod(uint64_t sample_period_bytes)
{
  tcmalloc::MallocExtension::SetProfileSamplingRate(sample_period_bytes);
}

/*
 * Thin C-callable wrapper around yb::MemTracker::GcTcmallocIfNeeded().
 *
 * The underlying routine (src/yb/util/mem_tracker.cc) is the exact same
 * logic used by tserver, master, and postgres backends to keep RSS
 * bounded: if tcmalloc's pageheap free overhead exceeds
 * FLAGS_tcmalloc_max_free_bytes_percentage of currently-allocated bytes,
 * return the excess to the OS via MallocExtension::ReleaseMemoryToSystem
 * in 1 MB chunks.
 * Returns 1 if a release was performed, 0 otherwise.
 */
bool yb_tcmalloc_gc_if_needed(void)
{
  return yb::MemTracker::GcTcmallocIfNeeded();
}
#endif // YB_GOOGLE_TCMALLOC
}

int main(int argc, char *argv[]) {
    return odyssey_main(argc, argv);
}
