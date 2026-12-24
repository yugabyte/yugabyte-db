# Copyright (c) YugabyteDB, Inc.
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

set(YB_PCH_PREFIX docdb)

# docdb_proto

YRPC_GENERATE(
        DOCDB_PROTO_SRCS DOCDB_PROTO_HDRS DOCDB_PROTO_TGTS
        SOURCE_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..
        BINARY_ROOT ${CMAKE_CURRENT_BINARY_DIR}/../..
        NO_SERVICE_MESSAGES_PROTO_FILES docdb.proto)

ADD_YB_LIBRARY(docdb_proto
        SRCS ${DOCDB_PROTO_SRCS}
        DEPS protobuf yb_common_proto dockv_proto
        NONLINK_DEPS ${DOCDB_PROTO_TGTS})

# DocDB-aware SST properties collectors (see properties_collector/README.md). Added before the
# postgres include_directories below so the subdirectory does not inherit include paths it must
# not depend on.
add_subdirectory(properties_collector)

include_directories(${YB_BUILD_ROOT}/postgres/include/server)
include_directories("${YB_BUILD_ROOT}/postgres_build/src/include")

set(DOCDB_SHARED_SRCS
        lock_util.cc
        object_lock_shared_state.cc
        )

set(DOCDB_SHARED_DEPS
        yb_util
        yb_common
        docdb_proto
        yb_dockv
        yb_util_shmem
        )

ADD_YB_LIBRARY(yb_docdb_shared
        SRCS ${DOCDB_SHARED_SRCS}
        DEPS ${DOCDB_SHARED_DEPS})

set(DOCDB_SRCS
        apply_transaction_state.cc
        bounded_rocksdb_iterator.cc
        compaction_file_filter.cc
        conflict_data.cc
        conflict_resolution.cc
        consensus_frontier.cc
        cql_operation.cc
        deadline_info.cc
        deadlock_detector.cc
        doc_boundary_values_extractor.cc
        doc_expr.cc
        doc_pg_expr.cc
        doc_pgsql_scanspec.cc
        doc_ql_filefilter.cc
        doc_ql_scanspec.cc
        doc_read_context.cc
        doc_reader.cc
        doc_reader_redis.cc
        doc_rowwise_iterator.cc
        doc_vector_index.cc
        doc_write_batch.cc
        doc_write_batch_cache.cc
        docdb-internal.cc
        docdb.cc
        docdb_compaction_context.cc
        docdb_compaction_filter_intents.cc
        docdb_debug.cc
        docdb_filter_policy.cc
        docdb_pgapi.cc
        docdb_rocksdb_util.cc
        docdb_statistics.cc
        docdb_util.cc
        hash_column_list_scan.cc
        hybrid_scan_choices.cc
        intent_aware_iterator.cc
        intent_format.cc
        iter_util.cc
        key_bounds.cc
        kv_debug.cc
        local_waiting_txn_registry.cc
        lock_batch.cc
        object_lock_manager.cc
        object_lock_shared_state_manager.cc
        pgsql_filtering_iterator.cc
        pgsql_operation.cc
        pgsql_read_request_ybctid_provider.cc
        pgsql_read_result.cc
        pgsql_vector_filter.cc
        ql_rocksdb_storage.cc
        ql_rowwise_iterator_interface.cc
        redis_operation.cc
        rocksdb_writer.cc
        sample_block_resolver.cc
        scan_choices.cc
        shared_lock_manager.cc
        transaction_dump.cc
        transaction_status_cache.cc
        wait_queue.cc
        )

# yb_pgbackend (the embedded PostgreSQL backend, including the ybgate C API) is linked PRIVATE so
# it does not leak through yb_docdb's public interface to docdb's consumers; a consumer that uses
# ybgate directly depends on yb_pgbackend itself.  See docdb_pgapi_private.h.
set(DOCDB_DEPS
        PRIVATE yb_pgbackend
        PUBLIC ann_methods
        PUBLIC docdb_proto
        PUBLIC hnsw
        PUBLIC ql_util
        PUBLIC rocksdb
        PUBLIC rpc_introspection_proto
        PUBLIC server_common
        PUBLIC vector_index
        PUBLIC yb_ash
        PUBLIC yb_common
        PUBLIC yb_docdb_properties_collector
        PUBLIC yb_docdb_shared
        PUBLIC yb_dockv
        PUBLIC yb_pggate
        PUBLIC yb_pggate_util
        PUBLIC yb_rocksutil
        PUBLIC yb_util
        )

ADD_YB_LIBRARY(yb_docdb
        SRCS ${DOCDB_SRCS}
        DEPS ${DOCDB_DEPS}
        NONLINK_DEPS postgres)

# Ensure protobuf headers we depend on are generated prior to building DocDB.
add_dependencies(
        yb_docdb_shared
        gen_src_yb_master_master_types_proto
        gen_src_yb_rpc_rpc_header_proto
        gen_src_yb_tablet_metadata_proto
        gen_src_yb_tablet_tablet_proto
        gen_src_yb_tserver_tserver_proto
)

# A library with common code shared between DocDB tests.
set(DOCDB_TEST_COMMON_SRCS
        docdb_test_util.cc
        docdb_test_base.cc
        in_mem_docdb.cc)

add_library(yb_docdb_test_common ${DOCDB_TEST_COMMON_SRCS})
target_link_libraries(yb_docdb_test_common
        yb_docdb
        yb_test_util
        yb_dockv_test_util)

set(YB_TEST_LINK_LIBS yb_common_test_util yb_docdb_test_common ${YB_MIN_TEST_LIBS})

ADD_YB_TEST(bounded_rocksdb_iterator-test)
ADD_YB_TEST(doc_operation-test)
ADD_YB_TEST(doc_vector_index-test)
ADD_YB_TEST(docdb_filter_policy-test)
YB_TEST_TARGET_LINK_LIBRARIES(docdb_filter_policy-test rocksdb_test_util)
ADD_YB_TEST(docdb-perf-test)
ADD_YB_TEST(docdb_pgapi-test)
YB_TEST_TARGET_LINK_LIBRARIES(docdb_pgapi-test yb_pgbackend)
ADD_YB_TEST(docdb_rocksdb_util-test)
ADD_YB_TEST(docdb-test)
ADD_YB_TEST(pgsql_cdr_stamping-test)
ADD_YB_TEST(docdb-ttl-test)
ADD_YB_TEST(docdb-test-wrapper)
ADD_YB_TEST(docrowwiseiterator-test)
ADD_YB_TEST(non_transactional_batch_writer-test)
ADD_YB_TEST(pgsql_operation_grouped_aggregate-test)
ADD_YB_TEST(pgsql_read_request_ybctid_provider-test)
ADD_YB_TEST(pgsql_read_result-test)
ADD_YB_TEST(randomized_docdb-test)
ADD_YB_TEST(sample_block_resolver-test)
ADD_YB_TEST(scan_choices-test)
ADD_YB_TEST(shared_lock_manager-test)
ADD_YB_TEST(consensus_frontier-test)
ADD_YB_TEST(compaction_file_filter-test)
ADD_YB_TEST(advisory_lock_doc_operation-test)

if(YB_BUILD_FUZZ_TARGETS)
  # A library with common code shared between DocDB fuzz tests.
  set(DOCDB_FUZZ_TARGET_COMMON_SRCS
      fuzz-targets/docdb_fuzz_target_util.cc)
  add_library(yb_docdb_fuzz_target_common ${DOCDB_FUZZ_TARGET_COMMON_SRCS})
  add_dependencies(yb_docdb_fuzz_target_common gen_src_yb_rpc_any_proto)
  set(YB_FUZZ_TARGET_LINK_LIBS yb_common_test_util yb_docdb_test_common
      yb_docdb_fuzz_target_common ${YB_MIN_TEST_LIBS})
  ADD_YB_FUZZ_TARGET(fuzz-targets/doc_key-fuzz_target)
  ADD_YB_FUZZ_TARGET(fuzz-targets/subdoc_key-fuzz_target)
endif()
