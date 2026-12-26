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

set(YB_PCH_PREFIX pgwrapper)

set(PGWRAPPER_SRCS
    pg_wrapper.cc)
set(PGWRAPPER_LIBS
    yb_ash
    yb_common
    yb_pggate_flags
    yb_process_wrapper
    yb_util)
ADD_YB_LIBRARY(yb_pgwrapper
               SRCS ${PGWRAPPER_SRCS}
               DEPS ${PGWRAPPER_LIBS}
               NONLINK_DEPS postgres)

include_directories(${YB_BUILD_ROOT}/postgres_build/src/include)

# We indirectly use some headers that are generated while processing the protobufs below.
add_dependencies(
  yb_pgwrapper
  gen_src_yb_tserver_backup_proto
  gen_src_yb_docdb_docdb_proto
  gen_src_yb_dockv_dockv_proto
  gen_src_yb_tablet_metadata_proto
  gen_src_yb_tablet_operations_proto
  gen_src_yb_tablet_tablet_proto
  gen_src_yb_tablet_tablet_types_proto
  gen_src_yb_tserver_tserver_proto
  gen_src_yb_tserver_tserver_types_proto
  gen_src_yb_cdc_cdc_consumer_proto
  gen_src_yb_cdc_xcluster_producer_proto
  gen_src_yb_encryption_encryption_proto
  gen_src_yb_master_master_heartbeat_proto
  gen_src_yb_master_master_types_proto
  gen_src_yb_tserver_tserver_service_proto
  gen_src_yb_rpc_any_proto
  gen_src_yb_consensus_consensus_types_proto
  )

set(PQ_UTILS_SRCS
    libpq_test_utils.cc
    libpq_utils.cc
    logical_replication_test_utils.cc
    pgvector_utils.cc)
set(PQ_UTILS_DEPS
    pq
    vector_index
    yb_common_proto
    yb_pggate_flags)
ADD_YB_LIBRARY(pq_utils
               SRCS ${PQ_UTILS_SRCS}
               DEPS ${PQ_UTILS_DEPS})

set(YSQL_BINARY_RUNNER_SRCS
    ysql_binary_runner.cc)
set(YSQL_BINARY_RUNNER_LIBS
    yb_util
    yb_pgwrapper
    pq_utils)
ADD_YB_LIBRARY(yb_ysql_binary_runner
               SRCS ${YSQL_BINARY_RUNNER_SRCS}
               DEPS ${YSQL_BINARY_RUNNER_LIBS})

set(PG_WRAPPER_TEST_BASE_SRCS
    libpq_test_base.cc
    pg_mini_test_base.cc
    pg_tablet_split_test_base.cc
    pg_test_utils.cc
    pg_wrapper_test_base.cc
    pg_ddl_atomicity_test_base.cc)
set(PG_WRAPPER_TEST_BASE_DEPS
    pq_utils
    yb_client_test_util
    yb_ysql_binary_runner)
ADD_YB_LIBRARY(pg_wrapper_test_base
               SRCS ${PG_WRAPPER_TEST_BASE_SRCS}
               DEPS ${PG_WRAPPER_TEST_BASE_DEPS})

target_link_libraries(pg_wrapper_test_base integration-tests)

set(GEO_TRANSACTIONS_TEST_BASE_SRCS
    geo_transactions_test_base.cc)
set(GEO_TRANSACTIONS_TEST_BASE_DEPS
    pg_wrapper_test_base)
ADD_YB_LIBRARY(geo_transactions_test_base
               SRCS ${GEO_TRANSACTIONS_TEST_BASE_SRCS}
               DEPS ${GEO_TRANSACTIONS_TEST_BASE_DEPS})

target_link_libraries(geo_transactions_test_base pg_wrapper_test_base integration-tests)

set(PG_LOCKS_TEST_BASE_SRCS
    pg_locks_test_base.cc)
set(PG_LOCKS_STATUS_TEST_BASE_DEPS
    geo_transactions_test_base
    pg_wrapper_test_base)
ADD_YB_LIBRARY(pg_locks_test_base
               SRCS ${PG_LOCKS_TEST_BASE_SRCS}
               DEPS ${PG_LOCKS_STATUS_TEST_BASE_DEPS})

target_link_libraries(pg_locks_test_base geo_transactions_test_base pg_wrapper_test_base integration-tests)

ADD_YB_TEST_LIBRARY(pg_vector_index_test_base
                    SRCS pg_vector_index_test_base.cc
                    DEPS pg_wrapper_test_base rocksdb_tools vector_index yb_common_test_util)

set(YSQL_UPGRADE_SRCS
    ysql_upgrade.cc)
set(YSQL_UPGRADE_DEPS
    yb_pgwrapper
    pq_utils)
ADD_YB_LIBRARY(ysql_upgrade
               SRCS ${YSQL_UPGRADE_SRCS}
               DEPS ${YSQL_UPGRADE_DEPS})

set(YB_TEST_LINK_LIBS
    yb_pgwrapper ql-dml-test-base pg_wrapper_test_base tools_test_utils geo_transactions_test_base
    pg_locks_test_base rocksdb_test_util rocksdb_tools yb-backup-test_base yb-tserver_util
    yb_common_test_util
    ${YB_MIN_TEST_LIBS})
ADD_YB_TEST(alter_schema_abort_txn-test)
ADD_YB_TEST(alter_table_with_concurrent_txn-test)
ADD_YB_TEST(clockbound_clock-test)
ADD_YB_TEST(colocation-test)
ADD_YB_TEST(create_abort-test)
ADD_YB_TEST(dist_trace-test)
YB_TEST_TARGET_LINK_LIBRARIES(dist_trace-test opentelemetry_proto)
ADD_YB_TEST(geo_transactions-test)
ADD_YB_TEST(geo_transactions_promotion-test)
ADD_YB_TEST(libpq_utils-test)
ADD_YB_TEST(pg_alter_table-test)
ADD_YB_TEST(pg_analyze-test)
ADD_YB_TEST(pg_analyze_read_time-test)
ADD_YB_TEST(pg_anonymizer-test)
ADD_YB_TEST(pg_ash-test)
ADD_YB_TEST(pg_auto_analyze-test)
ADD_YB_TEST(pg_backends-test)
ADD_YB_TEST(pg_misc_conflicts-test)
ADD_YB_TEST(pg_cache_refresh-test)
ADD_YB_TEST(pg_call_home-test)
ADD_YB_TEST(pg_cancel_transaction-test)
ADD_YB_TEST(pg_catalog_perf-test)
ADD_YB_TEST(pg_catalog_snapshot_too_old-test)
ADD_YB_TEST(pg_catcache_preload_mem-test)
ADD_YB_TEST(pg_read_time_response_cache-test)
ADD_YB_TEST(pg_catalog_version-test)
ADD_YB_TEST(pg_skip_intents_metrics-test)
ADD_YB_TEST(pg_cbo_dependent_flags-test)
if (NOT APPLE)
  # We disable this test when running on Apple platform as it does not support cgroups.
  ADD_YB_TEST(pg_cgroups-test)
endif()
ADD_YB_TEST(pg_analyze_mem-test)
ADD_YB_TEST(pg_clock_skew-test)
ADD_YB_TEST(pg_concurrent_ddls-test)
ADD_YB_TEST(pg_conn-test)
ADD_YB_TEST(pg_copy-test)
ADD_YB_TEST(pg_create_database-test)
ADD_YB_TEST(pg_db_pin_tracker-test)
ADD_YB_TEST(pg_ddl_atomicity-test)
ADD_YB_TEST(pg_ddl_atomicity_stress-test)
ADD_YB_TEST(pg_ddl_concurrency-test)
ADD_YB_TEST(pg_ddl_transaction-test)
ADD_YB_TEST(pg_debug_read_restarts-test)
ADD_YB_TEST(pg_drop_column_test)
ADD_YB_TEST(pg_export_snapshot-test)
ADD_YB_TEST(pg_explicit_lock-test)
ADD_YB_TEST(pg_fkey-test)
ADD_YB_TEST(pg_heap_snapshot-test)
ADD_YB_TEST(pg_hint_table-test)
ADD_YB_TEST(pg_index-test)
ADD_YB_TEST(pg_get_lock_status-test)
ADD_YB_TEST(pg_global_views-test)
ADD_YB_TEST(pg_index_backfill-test)
ADD_YB_TEST(pg_last_seen_ht_rollback-test)
ADD_YB_TEST(pg_large_in-test)
ADD_YB_TEST(pg_libpq-test)
ADD_YB_TEST(pg_libpq_err-test)
ADD_YB_TEST(pg_local_limit_optimization-test)
ADD_YB_TEST(pg_load_balancer-test)
ADD_YB_TEST(pg_master_failover-test)
ADD_YB_TEST(pg_mini-test)
ADD_YB_TEST(pg_namespace-test)
ADD_YB_TEST(pg_namespace_master_restart-test)
ADD_YB_TEST(pg_object_locks-test)
ADD_YB_TEST(pg_on_conflict-test)
ADD_YB_TEST(pg_op_buffering-test)
ADD_YB_TEST(pg_op_processing_order-test)
ADD_YB_TEST(pg_packed_insert-test)
ADD_YB_TEST(pg_packed_row-test)
ADD_YB_TEST(pg_perf-test)
ADD_YB_TEST(pg_persistence_stamping-test)
ADD_YB_TEST(pg_read_after_commit_visibility-test)
ADD_YB_TEST(pg_read_restart_memory-test)
ADD_YB_TEST(pg_read_time-test)
ADD_YB_TEST(pg_relcache_corruption_fallback-test)
ADD_YB_TEST(pg_relcache_init_internal_conn-test)
ADD_YB_TEST(pg_relcache_preload_mem-test)
ADD_YB_TEST(pg_row_lock-test)
ADD_YB_TEST(pg_server_restart-test)
ADD_YB_TEST(pg_shared_mem-test)
ADD_YB_TEST(pg_single_tserver-test)
ADD_YB_TEST(pg_startup_client_disconnect-test)
ADD_YB_TEST(pg_stat_activity-test)
ADD_YB_TEST(pg_stat_statements-test)
ADD_YB_TEST(pg_table_size-test)
ADD_YB_TEST(pg_tablespaces-test)
ADD_YB_TEST(pg_tablet_shutdown-test)
ADD_YB_TEST(pg_tablet_split-test)
ADD_YB_TEST(pg_temp_toast-test)
ADD_YB_TEST(pg_terminate_backend-test)
ADD_YB_TEST(pg_type-test)
YB_TEST_TARGET_LINK_LIBRARIES(pg_type-test yb_pgbackend)
ADD_YB_TEST(pg_txn-test)
ADD_YB_TEST(pg_txn_status-test)
ADD_YB_TEST(pg_txn_site-test)
ADD_YB_TEST(pg_txn_site_flags-test)
ADD_YB_TEST(pg_txn_site_multinode-test)
ADD_YB_TEST(pg_txn_site_skew-test)
ADD_YB_TEST(pg_vector-test)
ADD_YB_TEST(pg_vector_index-itest)
ADD_YB_TEST(pg_wait_on_conflict-test)
ADD_YB_TEST(pg_wrapper-test)
ADD_YB_TEST(orphaned_tablet_cleanup-test)
ADD_YB_TEST(pg_retryable_request-test)
ADD_YB_TEST(pg_advisory_lock-test)
ADD_YB_TEST(pg_yb_index_check-test)
ADD_YB_TEST(pg_skip_prefix_lock-test)
ADD_YB_TEST(pg_intents_flush_opid_modify-test)
ADD_YB_TEST(pg_table_cache-test)
ADD_YB_TEST(transaction_status_check-test)
ADD_YB_TEST(txn_error_injection-test)
ADD_YB_TEST(ysqlsh_history-test)

ADD_YB_TEST_DEPENDENCIES(pg_packed_row-test log-dump)

# This is really a tool, not a test, but uses a lot of existing test infrastructure.
ADD_YB_TEST(create_initial_sys_catalog_snapshot)
set(CREATE_INITIAL_SYS_CATALOG_SNAPSHOT_TOOL_PATH ${LAST_ADDED_TEST_BINARY_PATH})
set(CREATE_INITIAL_SYS_CATALOG_SNAPSHOT_TARGET_NAME ${LAST_ADDED_TEST_BINARY_NAME})

set(gen_initial_sys_catalog_snapshot_cmd
    "${CMAKE_COMMAND}" -E env "YB_BUILD_ROOT=$ENV{YB_BUILD_ROOT}"
    "${BUILD_SUPPORT_DIR}/gen_initial_sys_catalog_snapshot_wrapper")
if(NOT "${YB_DYNAMICALLY_LINKED_EXE_SUFFIX}" STREQUAL "")
  list(APPEND gen_initial_sys_catalog_snapshot_cmd
       "--dynamically_linked_exe_suffix=${YB_DYNAMICALLY_LINKED_EXE_SUFFIX}")
endif()

add_custom_target(
  initial_sys_catalog_snapshot ALL
  COMMAND ${gen_initial_sys_catalog_snapshot_cmd})

add_dependencies(
  initial_sys_catalog_snapshot
  run-with-timeout
  "${CREATE_INITIAL_SYS_CATALOG_SNAPSHOT_TARGET_NAME}"
  "${YB_MASTER_DYNAMIC_EXE_NAME}"
  "${YB_TSERVER_DYNAMIC_EXE_NAME}"
  gen_auto_flags_json
  postgres)

set(PG_VECTOR_INDEX_TESTS
    pg_vector_index-test
    pg_vector_index_bootstrap-test
    pg_vector_index_clone-test
    pg_vector_index_reverse_mapping-test
    pg_vector_index_single_server-test
    pg_vector_index_snapshot-test
    pg_vector_index_split-test
    pg_vector_index_util-test)
foreach(test ${PG_VECTOR_INDEX_TESTS})
  ADD_YB_TEST(${test})
  YB_TEST_TARGET_LINK_LIBRARIES(${test} pg_vector_index_test_base)
  # Without the snapshot, the mini cluster runs initdb itself, which is too slow under sanitizers,
  # e.g. for the clone scenarios.
  ADD_YB_TEST_DEPENDENCIES(${test} initial_sys_catalog_snapshot)
endforeach()

add_custom_target(
  update_ysql_migrations ALL
  COMMAND ${CMAKE_COMMAND} -E remove_directory
    ${YB_BUILD_ROOT}/share/ysql_migrations
  COMMAND ${CMAKE_COMMAND} -E copy_directory
    ${CMAKE_CURRENT_SOURCE_DIR}/ysql_migrations
    ${YB_BUILD_ROOT}/share/ysql_migrations
  COMMENT "Updating YSQL migrations")
