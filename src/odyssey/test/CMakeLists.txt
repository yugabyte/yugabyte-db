
set(od_test_binary od_unit-test) # YB: was odyssey_test
set(od_test_src
    odyssey_test.c
    yb_od_unit.cc # YB
    machinarium/test_init.c
    machinarium/test_create0.c
    machinarium/test_create1.c
    machinarium/test_config.c
    machinarium/test_context_switch.c
    machinarium/test_sleep.c
    machinarium/test_sleep_yield.c
    machinarium/test_sleep_cancel0.c
    machinarium/test_join.c
    machinarium/test_condition0.c
    machinarium/test_eventfd.c
    machinarium/test_stat.c
    machinarium/test_signal0.c
    machinarium/test_signal1.c
    machinarium/test_signal2.c
    machinarium/test_channel_create.c
    machinarium/test_channel_rw0.c
    machinarium/test_channel_rw1.c
    machinarium/test_channel_rw2.c
    machinarium/test_channel_rw3.c
    machinarium/test_channel_rw4.c
    machinarium/test_channel_timeout.c
    machinarium/test_channel_cancel.c
    machinarium/test_channel_shared_create.c
    machinarium/test_channel_shared_rw0.c
    machinarium/test_channel_shared_rw1.c
    machinarium/test_channel_shared_rw2.c
    machinarium/test_sleeplock.c
    machinarium/test_producer_consumer0.c
    machinarium/test_producer_consumer1.c
    machinarium/test_producer_consumer2.c
    machinarium/test_io_new.c
    machinarium/test_connect.c
    machinarium/test_connect_timeout.c
    machinarium/test_connect_cancel0.c
    machinarium/test_connect_cancel1.c
    machinarium/test_accept_timeout.c
    machinarium/test_accept_cancel.c
    machinarium/test_wait_list_without_notify.c
    machinarium/test_wait_list_notify_after_wait.c
    machinarium/test_wait_list_one_producer_multiple_consumers.c
    machinarium/test_wait_list_one_producer_multiple_consumers_threads.c
    machinarium/test_getaddrinfo0.c
    machinarium/test_getaddrinfo1.c
    machinarium/test_getaddrinfo2.c
    machinarium/test_client_server0.c
    machinarium/test_client_server1.c
    machinarium/test_client_server2.c
    machinarium/test_client_server_unix_socket.c
    machinarium/test_read_10mb0.c
    machinarium/test_read_10mb1.c
    machinarium/test_read_10mb2.c
    machinarium/test_read_timeout.c
    machinarium/test_read_cancel.c
    machinarium/test_read_var.c
    machinarium/test_tls0.c
    machinarium/test_tls_unix_socket.c
    machinarium/test_tls_read_10mb0.c
    machinarium/test_tls_read_10mb1.c
    machinarium/test_tls_read_10mb2.c
    machinarium/test_tls_read_multithread.c
    machinarium/test_tls_read_var.c
    machinarium/yb_test_tls_cache.c # YB
        ../sources/attribute.c
        ../sources/tdigest.c
        ../sources/util.h
        ../sources/build.h
        ../sources/debugprintf.h
        ../sources/hba.c
        ../sources/hba_rule.c
        ../sources/hba_reader.c
        odyssey/test_attribute.c
        odyssey/test_tdigest.c
        odyssey/test_util.c
        odyssey/test_locks.c
        odyssey/test_hba_parse.c
   )

file(COPY machinarium/ca.crt DESTINATION machinarium)
file(COPY machinarium/client.crt DESTINATION machinarium)
file(COPY machinarium/client.key DESTINATION machinarium)
file(COPY machinarium/server.crt DESTINATION machinarium)
file(COPY machinarium/server.key DESTINATION machinarium)
# YB: test workers only receive the tests-* directories
set(yb_od_test_dir "${YB_BUILD_ROOT}/tests-odyssey")
file(COPY machinarium/ca.crt machinarium/client.crt machinarium/client.key
          machinarium/server.crt machinarium/server.key
     DESTINATION "${yb_od_test_dir}/machinarium")

include_directories("${PROJECT_SOURCE_DIR}/")
include_directories("${PROJECT_SOURCE_DIR}/sources/")
include_directories("${PROJECT_BINARY_DIR}/")
include_directories("${PROJECT_SOURCE_DIR}/test")
include_directories("${PROJECT_BINARY_DIR}/test")

# YB: machinarium_private.h needs the build.h generated for machinarium
set_source_files_properties(machinarium/yb_test_tls_cache.c PROPERTIES
    INCLUDE_DIRECTORIES "${PROJECT_BINARY_DIR}/third_party/machinarium/sources")

add_executable(${od_test_binary} ${od_test_src})
add_dependencies(${od_test_binary} build_libs ${od_binary})
# YB: register with ctest the way ADD_YB_TEST does
set_target_properties(${od_test_binary} PROPERTIES
                      RUNTIME_OUTPUT_DIRECTORY "${yb_od_test_dir}")
if(YB_BUILD_TESTS)
    add_dependencies(${od_test_binary} run-with-timeout)
    add_custom_target(odyssey_${od_test_binary} DEPENDS ${od_test_binary})
    add_test(odyssey_${od_test_binary} "${BUILD_SUPPORT_DIR}/run-test.sh"
             "${yb_od_test_dir}/${od_test_binary}")
endif()

if(THREADS_HAVE_PTHREAD_ARG)
    set_property(TARGET ${od_test_binary} PROPERTY COMPILE_OPTIONS "-pthread")
    set_property(TARGET ${od_test_binary} PROPERTY INTERFACE_COMPILE_OPTIONS "-pthread")
endif()

target_link_libraries(${od_test_binary} ${od_libraries} ${CMAKE_THREAD_LIBS_INIT} m
                      gtest) # YB

if (BUILD_COMPRESSION)
    target_link_libraries(${od_test_binary} ${compression_libraries})
endif()
