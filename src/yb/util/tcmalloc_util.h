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

#pragma once

// Utilities for using tcmalloc. Here we abstract away some differences between gperftools
// and Google tcmalloc implementations, as well as the case when tcmalloc is not used.

#include <cstdint>
#include <functional>
#include <optional>

#include "yb/util/status_fwd.h"

namespace yb {

// Returns the tcmalloc property with the given name, or 0 if tcmalloc is not used. In case of an
// error, logs it as DFATAL and returns 0.
uint64_t GetTCMallocProperty(const char* prop);

// Returns the number of bytes of physical memory used by tcmalloc. This excludes any unmapped
// free list pages. Returns 0 if tcmalloc is not being used.
int64_t GetTCMallocPhysicalBytesUsed();

int64_t GetTCMallocCurrentAllocatedBytes();

// This correspondins to the generic.heap_size property of Google TCMalloc, which does not include
// unmapped pages. For gperftools TCMalloc, this function subtracts the unmapped pages.
int64_t GetTCMallocCurrentHeapSizeBytes();

// This is used for the root memtracker.
int64_t GetTCMallocActualHeapSizeBytes();

int64_t GetTCMallocPageHeapFreeBytes();

int64_t GetTCMallocPageHeapUnmappedBytes();

// Attempts to return the given number of bytes to the operating system.
void TCMallocReleaseMemoryToSystem(int64_t bytes);

// Like TCMallocReleaseMemoryToSystem, but Google TCMalloc also releases the free pages that it
// would otherwise keep mapped to cover the peak demand of the last few minutes.
void TCMallocReleaseMemoryToSystemIgnoringRecentDemand(int64_t bytes);

// Like TCMallocReleaseMemoryToSystem, but for this call only, Google TCMalloc keeps the free pages
// in partially used hugepages that cover the peak demand of the given lookbacks instead of those
// of its process-wide lookbacks. Zero disables the corresponding lookback.
void TCMallocReleaseMemoryToSystemWithLookbacks(
    int64_t bytes, int64_t short_interval_ms, int64_t long_interval_ms);

// Like TCMallocReleaseMemoryToSystemIgnoringRecentDemand(max_bytes), but in calls of chunk_bytes
// (one call if chunk_bytes <= 0). Each call holds the page heap lock only while it releases its
// chunk; between calls this thread sleeps for pause_us (yields if 0), so that threads waiting for
// the lock can take it. Stops after max_bytes, once done() returns true after a chunk, or when
// there is nothing left to release. Returns the bytes released.
int64_t TCMallocReleaseMemoryToSystemInChunksIgnoringRecentDemand(
    int64_t max_bytes, int64_t chunk_bytes, int64_t pause_us, const std::function<bool()>& done);

// Returns the objects cached in every per-CPU cache to the central free lists. Does nothing unless
// Google TCMalloc runs with per-CPU caches.
void TCMallocDrainCpuCaches();

void SetTCMallocTotalThreadCacheSize(int64_t max_size);

// Sets tcmalloc properties based on the flags, as well as default values of some tcmalloc-related
// flags.
//
// mem_limit is the maximum amount of memory that can be used by tcmalloc. Usually it is the same as
// the hard limit of the root memory tracker.
void ConfigureTCMalloc(int64_t mem_limit);

int64_t GetTCMallocSamplingPeriod();

void SetTCMallocSamplingPeriod(int64_t sample_period_bytes);

// If tcmalloc_background_thread is set, starts a thread that runs Google TCMalloc's
// ProcessBackgroundActions loop for the rest of the process lifetime, and applies the
// tcmalloc_background_release_rate_bytes_per_sec and tcmalloc_skip_subrelease_*_interval_secs
// flags. The thread reclaims idle per-CPU and transfer caches and releases page heap memory at the
// background release rate. Does nothing without Google TCMalloc, if it does not support background
// actions on this platform, or if the thread was already started.
Status StartTCMallocBackgroundThread();

// Whether free page heap memory is released by the background thread instead of in bursts: the
// thread runs and tcmalloc_background_release_rate_bytes_per_sec is positive.
bool TCMallocBackgroundReleaseEnabled();

}  // namespace yb
