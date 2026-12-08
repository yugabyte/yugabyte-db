# Licensed to the Apache Software Foundation (ASF) under one
# or more contributor license agreements.  See the NOTICE file
# distributed with this work for additional information
# regarding copyright ownership.  The ASF licenses this file
# to you under the Apache License, Version 2.0 (the
# "License"); you may not use this file except in compliance
# with the License.  You may obtain a copy of the License at
#
#   http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing,
# software distributed under the License is distributed on an
# "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
# KIND, either express or implied.  See the License for the
# specific language governing permissions and limitations
# under the License.
#
# The following only applies to changes made to this file as part of YugabyteDB development.
#
# Portions Copyright (c) YugabyteDB, Inc.
#
# Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
# in compliance with the License.  You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software distributed under the License
# is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
# or implied.  See the License for the specific language governing permissions and limitations
# under the License.
#

set(YB_PCH_PREFIX util)
set(YB_PCH_DEP_LIBS gmock gtest gutil icui18n icuuc libev protoc)

#######################################
# protoc-gen-insertions
#######################################

add_executable(protoc-gen-insertions protoc-gen-insertions.cc)
target_link_libraries(protoc-gen-insertions gutil protobuf protoc ${YB_BASE_LIBS})

#######################################
# histogram_proto
#######################################

PROTOBUF_GENERATE_CPP(
  HISTOGRAM_PROTO_SRCS HISTOGRAM_PROTO_HDRS HISTOGRAM_PROTO_TGTS
  SOURCE_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..
  BINARY_ROOT ${CMAKE_CURRENT_BINARY_DIR}/../..
  PROTO_FILES histogram.proto)
ADD_YB_LIBRARY(histogram_proto
  SRCS ${HISTOGRAM_PROTO_SRCS}
  DEPS protobuf
  NONLINK_DEPS ${HISTOGRAM_PROTO_TGTS})

#######################################
# pb_util_proto
#######################################

PROTOBUF_GENERATE_CPP(
  PB_UTIL_PROTO_SRCS PB_UTIL_PROTO_HDRS PB_UTIL_PROTO_TGTS
  SOURCE_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..
  BINARY_ROOT ${CMAKE_CURRENT_BINARY_DIR}/../..
  PROTO_FILES pb_util.proto)
ADD_YB_LIBRARY(pb_util_proto
  SRCS ${PB_UTIL_PROTO_SRCS}
  DEPS protobuf
  NONLINK_DEPS ${PB_UTIL_PROTO_TGTS})

############################################################
# Version stamp
############################################################

# Unlike CMAKE_CURRENT_BINARY_DIR, CMAKE_BINARY_DIR is always the root of
# the build directory.
set(VERSION_STAMP_FILE ${CMAKE_BINARY_DIR}/version_metadata.json)

list(APPEND GEN_VERSION_INFO_COMMAND "${YB_SRC_ROOT}/python/yugabyte/gen_version_info.py")
list(APPEND GEN_VERSION_INFO_COMMAND "--build-type=${CMAKE_BUILD_TYPE}")
if(YB_GIT_HASH)
  message(STATUS "Provided git hash: ${YB_GIT_HASH}")
  list(APPEND GEN_VERSION_INFO_COMMAND "--git-hash=${YB_GIT_HASH}")
endif()
list(APPEND GEN_VERSION_INFO_COMMAND "${VERSION_STAMP_FILE}")
add_custom_target(gen_version_info
    COMMAND ${GEN_VERSION_INFO_COMMAND}
    BYPRODUCTS "${VERSION_STAMP_FILE}")

#######################################
# yb_util
#######################################

if (APPLE)
  set(SEMAPHORE_CC "semaphore_macosx.cc")
else ()
  set(SEMAPHORE_CC "semaphore.cc")
endif()

set(UTIL_SRCS
  ${SEMAPHORE_CC}
  abort_source.cc
  aggregate_stats.cc
  allocation_tracker.cc
  async_util.cc
  flags/auto_flags.cc
  flags/auto_flags_util.cc
  async_task_util.cc
  atomic.cc
  background_task.cc
  backoff_waiter.cc
  bitmap.cc
  bloom_filter.cc
  byte_buffer.cc
  bytes_formatter.cc
  cache_metrics.cc
  cgroups.cc
  coding.cc
  concurrent_value.cc
  condition_variable.cc
  countdown_latch.cc
  cpu_sharded.cc
  crash_point.cc
  crc.cc
  crc32c/crc32c_abseil.cc
  crc32c/cpu_detect.cc
  cross_thread_mutex.cc
  crypt.cc
  csv_util.cc
  curl_util.cc
  date_time.cc
  debug-util.cc
  dynamic_bitset.cc
  symbolize.cc
  libbacktrace_util.cc
  source_location.cc
  debug/lock_debug.cc
  debug/long_operation_tracker.cc
  debug/trace_event_impl.cc
  debug/trace_event_impl_constants.cc
  debug/trace_event_synthetic_delay.cc
  decimal.cc
  delayer.cc
  disk_space_checker.cc
  dist_trace.cc
  drive_io_stats.cc
  enums.cc
  env.cc
  env_posix.cc
  env_util.cc
  errno.cc
  ev_util.cc
  failure_detector.cc
  fast_varint.cc
  faststring.cc
  fault_injection.cc
  file_system.cc
  file_system_mem.cc
  file_system_posix.cc
  flags/flag_tags.cc
  flags/flags.cc
  flags/flags_callback.cc
  format.cc
  hdr_histogram.cc
  hexdump.cc
  html_print_helper.cc
  json_document.cc
  jsonwriter.cc
  jwt_util.cc
  jwtcpp_util.cc
  keyed_fingerprint.cc
  locks.cc
  logging.cc
  malloc.cc
  math_util.cc
  mem_tracker.cc
  memcmpable_varint.cc
  memenv/memenv.cc
  memory/arena.cc
  memory/mc_types.cc
  memory/memory.cc
  metric_entity.cc
  metrics.cc
  metrics_aggregator.cc
  metrics_writer.cc
  monotime.cc
  mutex.cc
  net/dns_resolver.cc
  net/inetaddress.cc
  net/net_util.cc
  net/sockaddr.cc
  net/rate_limiter.cc
  net/socket.cc
  net/tunnel.cc
  ntp_clock.cc
  oid_generator.cc
  one_time_bool.cc
  operation_counter.cc
  os-util.cc
  path_util.cc
  pb_util-internal.cc
  pb_util.cc
  perf_util.cc
  pg_util.cc
  physical_time.cc
  port_picker.cc
  priority_thread_pool.cc
  prometheus_metric_filter.cc
  pstack_watcher.cc
  random_util.cc
  redis_util.cc
  ref_cnt_buffer.cc
  rolling_log.cc
  rw_mutex.cc
  rw_semaphore.cc
  rwc_lock.cc
  shared_mem.cc
  shutdown_controller.cc
  signal_util.cc
  slice.cc
  slice_parts.cc
  spinlock_profiling.cc
  split.cc
  stack_trace.cc
  stack_trace_tracker.cc
  stats/iostats_context_imp.cc
  stats/perf_level_imp.cc
  status.cc
  status_callback.cc
  stol_utils.cc
  storage_tier.cc
  strand.cc
  string_case.cc
  string_trim.cc
  string_util.cc
  striped64.cc
  subprocess.cc
  sync_point.cc
  tcmalloc_profile.cc
  tcmalloc_trace.cc
  tcmalloc_util.cc
  test_graph.cc
  test_kill.cc
  thread.cc
  thread_restrictions.cc
  threadlocal.cc
  thread_pool.cc
  threadpool.cc
  timestamp.cc
  tostring.cc
  trace.cc
  tsan_util.cc
  two_group_mutex.cc
  ulimit.cc
  ulimit_util.cc
  url-coding.cc
  user.cc
  uuid.cc
  varint.cc
  write_buffer.cc
  yb_partition.cc
  zlib.cc
  callsite_profiling.cc
  thread_holder.cc
  )

set(OPENTELEMETRY_LIBRARIES
  opentelemetry_trace
  opentelemetry_exporter_otlp_http
  opentelemetry_resources
  opentelemetry_common
  opentelemetry_proto)

set(UTIL_LIBS
  absl
  boost_system
  boost_thread
  boost_atomic
  icui18n
  icuuc
  crcutil
  crypt_blowfish
  gflags
  glog
  gutil
  histogram_proto
  libev
  pb_util_proto
  protobuf
  unwind
  zlib
  ${OPENSSL_CRYPTO_LIBRARY}
  ${OPENSSL_SSL_LIBRARY}
  ${OPENTELEMETRY_LIBRARIES})

if(NOT APPLE)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -DROCKSDB_FALLOCATE_PRESENT")
  set(UTIL_LIBS
    ${UTIL_LIBS}
    rt
    libbacktrace)
endif()

# We used to add tcmalloc as a dependency of yb_util here, but in D20382 we started linking tcmalloc
# as a static library directy into each executable, to ensure that it is initialized earlier than
# any shared library. On macOS tcmalloc is instead a shared library (it installs a malloc zone at
# load time), and yb_util/yb_test_util link it explicitly below so their references to the tcmalloc
# API (MallocExtension/MallocHook/HeapProfiler/ProfilerStart) resolve at link time.

# We need libdl for accessing library load addresses.
list(APPEND UTIL_LIBS curl dl)

ADD_YB_LIBRARY(yb_util
  SRCS ${UTIL_SRCS}
  DEPS ${UTIL_LIBS})

add_dependencies(yb_util gen_version_info)

configure_file(
  ${CMAKE_SOURCE_DIR}/src/yb/gflag_allowlist.txt
  ${CMAKE_BINARY_DIR}/gflag_allowlist.txt
  COPYONLY)

#######################################
# yb_util_shmem
#######################################

set(UTIL_SHMEM_SRCS
  shmem/annotations.cc
  shmem/reserved_address_segment.cc
  shmem/robust_mutex.cc
  shmem/shared_mem_allocator.cc
  shmem/shared_mem_segment.cc
  )

set(UTIL_SHMEM_LIBS
  yb_util)

ADD_YB_LIBRARY(yb_util_shmem
  SRCS ${UTIL_SHMEM_SRCS}
  DEPS ${UTIL_SHMEM_LIBS})

#######################################
# yb_test_util
#######################################

ADD_YB_TEST_LIBRARY(
  yb_test_util
  SRCS logging_test_util.cc memory/memory_usage_test_util.cc test_util.cc
       multi_drive_test_env.cc power_loss_env.cc
  DEPS gflags glog gmock gtest yb_util yb_util_shmem)

if(APPLE AND "${YB_TCMALLOC_ENABLED}" STREQUAL "1")
  # See the comment above ADD_YB_LIBRARY(yb_util): on macOS tcmalloc/profiler are shared libraries
  # linked here so the tcmalloc API symbols these libraries reference resolve at link time.
  target_link_libraries(yb_util tcmalloc profiler)
  target_link_libraries(yb_test_util tcmalloc profiler)
endif()

#######################################
# yb_test_main
#######################################

ADD_YB_TEST_LIBRARY(yb_test_main
                    SRCS test_main.cc
                    DEPS gflags glog gmock gtest yb_util yb_test_util)

if(NOT APPLE)
  target_link_libraries(yb_test_main rt)
endif()

#######################################
# yb_benchmark_main
#######################################

ADD_YB_TEST_LIBRARY(yb_benchmark_main
                    SRCS benchmark_main.cc
                    DEPS gbenchmark gflags glog yb_util)

#######################################
# Unit tests
#######################################

set(YB_TEST_LINK_LIBS yb_test_util gutil gmock gtest
    ${YB_MIN_TEST_LIBS})
ADD_YB_TEST(absl_mutex-test)
ADD_YB_TEST(atomic-test)
ADD_YB_TEST(background_task-test)
ADD_YB_TEST(backoff_waiter-test)
ADD_YB_TEST(bit-util-test)
ADD_YB_TEST(bitmap-test)
ADD_YB_TEST(blocking_queue-test)
ADD_YB_TEST(bloom_filter-test)
ADD_YB_TEST(byte_buffer-test)
ADD_YB_TEST(bytes_formatter-test)
if (NOT APPLE)
  # We disable this test when running on Apple platform as it does not support cgroups.
  ADD_YB_TEST(cgroups-test)
endif()
ADD_YB_TEST(callback_bind-test)
ADD_YB_TEST(countdown_latch-test)
ADD_YB_TEST(crash_point-test)
ADD_YB_TEST(crc-test)
YB_TEST_TARGET_LINK_LIBRARIES(crc-test.cc yb_ash)
ADD_YB_TEST(crypt-test)
ADD_YB_TEST(date_time-test)
ADD_YB_TEST(debug-util-test)
ADD_YB_TEST(decimal-test)
ADD_YB_TEST(disk_space_checker-test)
ADD_YB_TEST(drive_io_stats-test)
ADD_YB_TEST(dynamic_bitset-test)
ADD_YB_TEST(env-test LABELS no_tsan)
ADD_YB_TEST(errno-test)
ADD_YB_TEST(failure_detector-test)
ADD_YB_TEST(fast_varint-test)
ADD_YB_TEST(flags/auto_flags-test)
ADD_YB_TEST(flags/flag_tags-test)
ADD_YB_TEST(flags/flags-test)
ADD_YB_TEST(flags/flag_validators-test)
ADD_YB_TEST(flags/flags_callback-test)
ADD_YB_TEST(format-test RUN_SERIAL true)
ADD_YB_TEST(hash_util-test)
ADD_YB_TEST(hdr_histogram-test)
ADD_YB_TEST(inline_slice-test)
ADD_YB_TEST(json_document-test)
ADD_YB_TEST(jwt_util-test)
ADD_YB_TEST(jwtcpp_util-test)
ADD_YB_TEST(keyed_fingerprint-test)
ADD_YB_TEST(lockfree-test)
ADD_YB_TEST(logging-test)
ADD_YB_TEST(lru_cache-test)
ADD_YB_TEST(map-util-test)
ADD_YB_TEST(memcmpable_varint-test LABELS no_tsan)
ADD_YB_TEST(memenv/memenv-test)
ADD_YB_TEST(memory/arena-test)
ADD_YB_TEST(memory/mc_types-test)
ADD_YB_TEST(memory/memory_usage-test)
ADD_YB_TEST(memory/tracked_shared_ptr-test)
ADD_YB_TEST(mem_tracker-test)
ADD_YB_TEST(metrics-test)
ADD_YB_TEST(monotime-test)
ADD_YB_TEST(mt-hdr_histogram-test RUN_SERIAL true)
ADD_YB_TEST(mt-metrics-test RUN_SERIAL true)
ADD_YB_TEST(mt-threadlocal-test RUN_SERIAL true)
ADD_YB_TEST(net/dns_resolver-test)
ADD_YB_TEST(net/inetaddress-test)
ADD_YB_TEST(net/net_util-test)
ADD_YB_TEST(net/rate_limiter-test)
ADD_YB_TEST(numbered_deque-test)
ADD_YB_TEST(object_pool-test)
ADD_YB_TEST(operation_counter-test)
ADD_YB_TEST(os-util-test)
ADD_YB_TEST(path_util-test)
ADD_YB_TEST(priority_queue-test)
ADD_YB_TEST(priority_thread_pool-test)
ADD_YB_TEST(prometheus_metric_filter-test)
ADD_YB_TEST(pstack_watcher-test)
ADD_YB_TEST(random-test)
ADD_YB_TEST(random_util-test)
ADD_YB_TEST(range-test)
ADD_YB_TEST(ref_cnt_buffer-test)
ADD_YB_TEST(result-test)
ADD_YB_TEST(rolling_log-test)
ADD_YB_TEST(rw_mutex-test)
ADD_YB_TEST(rw_semaphore-test)
ADD_YB_TEST(rwc_lock-test)
if (NOT IS_ASAN)
  # We disable this test when Undefined Behavior Sanitizer turned on (which is enabled in ASAN
  # builds). This test involves some integer overflows.
  ADD_YB_TEST(safe_math-test)
endif()
ADD_YB_TEST(scope_exit-test)
ADD_YB_TEST(shared_mem-test)
ADD_YB_TEST(shmem/annotations-test)
ADD_YB_TEST(shmem/reserved_address_segment-test)
ADD_YB_TEST(shmem/robust_hash_map-test)
ADD_YB_TEST(shmem/robust_intrusive_list-test)
ADD_YB_TEST(shmem/robust_lent_object-test)
ADD_YB_TEST(shmem/robust_mutex-test)
ADD_YB_TEST(shmem/shared_mem_allocator-test)
ADD_YB_TEST(slice-test)
ADD_YB_TEST(spinlock_profiling-test)
ADD_YB_TEST(split-test)
ADD_YB_TEST(stats/iostats_context_test)
ADD_YB_TEST(status-test)
ADD_YB_TEST(stol_utils-test)
ADD_YB_TEST(string_case-test)
ADD_YB_TEST(string_trim-test)
ADD_YB_TEST(striped64-test)
ADD_YB_TEST(strongly_typed_uuid-test)
ADD_YB_TEST(subprocess-test)
ADD_YB_TEST(sync_point-test)
ADD_YB_TEST(taskstream-test)
ADD_YB_TEST(tcmalloc_profile-test)
ADD_YB_TEST(thread-test)
ADD_YB_TEST(thread_pool-test)
ADD_YB_TEST(threadpool-test)
ADD_YB_TEST(tostring-test)
ADD_YB_TEST(trace-test)
ADD_YB_TEST(two_group_mutex-test)
ADD_YB_TEST(url-coding-test)
ADD_YB_TEST(user-test)
ADD_YB_TEST(uuid-test)
ADD_YB_TEST(varint-test)
ADD_YB_TEST(write_buffer-test)
ADD_YB_TEST(enums-test)

#######################################
# jsonwriter_test_proto
#######################################

PROTOBUF_GENERATE_CPP(
  JSONWRITER_TEST_PROTO_SRCS JSONWRITER_TEST_PROTO_HDRS JSONWRITER_TEST_PROTO_TGTS
  SOURCE_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..
  BINARY_ROOT ${CMAKE_CURRENT_BINARY_DIR}/../..
  PROTO_FILES jsonwriter_test.proto)
ADD_YB_LIBRARY(
    jsonwriter_test_proto
    SRCS ${JSONWRITER_TEST_PROTO_SRCS} ${JSONWRITER_TEST_PROTO_HDRS})
add_dependencies(jsonwriter_test_proto ${JSONWRITER_TEST_PROTO_TGTS})
target_link_libraries(jsonwriter_test_proto protobuf)

#######################################
# jsonwriter-test
#######################################

ADD_YB_TEST(jsonwriter-test)
YB_TEST_TARGET_LINK_LIBRARIES(jsonwriter-test jsonwriter_test_proto)

#######################################
# proto_container_test_proto
#######################################

PROTOBUF_GENERATE_CPP(
  PROTO_CONTAINER_TEST_PROTO_SRCS PROTO_CONTAINER_TEST_PROTO_HDRS PROTO_CONTAINER_TEST_PROTO_TGTS
  SOURCE_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..
  BINARY_ROOT ${CMAKE_CURRENT_BINARY_DIR}/../..
  PROTO_FILES
    proto_container_test.proto
    proto_container_test2.proto
    proto_container_test3.proto)
ADD_YB_LIBRARY(proto_container_test_proto
               SRCS ${PROTO_CONTAINER_TEST_PROTO_SRCS} ${PROTO_CONTAINER_TEST_PROTO_HDRS})
add_dependencies(proto_container_test_proto ${PROTO_CONTAINER_TEST_PROTO_TGTS})
target_link_libraries(proto_container_test_proto protobuf)

#######################################
# pb_util-test
#######################################

ADD_YB_TEST(pb_util-test)
YB_TEST_TARGET_LINK_LIBRARIES(pb_util-test proto_container_test_proto)

ADD_YB_TEST(uint_set-test)
YB_TEST_TARGET_LINK_LIBRARIES(uint_set-test proto_container_test_proto)

#######################################
# Microbenchmarks
#######################################

ADD_YB_BENCHMARK(crc-benchmark)
ADD_YB_BENCHMARK(mutex-benchmark DEPS absl)
ADD_YB_BENCHMARK(shared_mutex-benchmark DEPS absl)
