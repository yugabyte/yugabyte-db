
# YB: the defaults of the YB_OD_TEST_* variables, see the top of ../CMakeLists.txt
if("${YB_OD_TEST_REPORTER_SOURCES}" STREQUAL "")
    set(YB_OD_TEST_REPORTER_SOURCES yb_od_unit_plain.c)
endif()
if("${YB_OD_TEST_OUTPUT_DIR}" STREQUAL "")
    set(YB_OD_TEST_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}")
endif()

set(od_test_binary od_unit-test) # YB: was odyssey_test
set(od_test_src
    odyssey_test.c
    ${YB_OD_TEST_REPORTER_SOURCES} # YB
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
    machinarium/yb_test_tls_passphrase.c # YB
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
# YB: The tests open ./machinarium/<cert>. The reporter makes the copies next to
# the binary reachable, whatever directory the binary is started from.
file(COPY machinarium/ca.crt machinarium/client.crt machinarium/client.key
          machinarium/server.crt machinarium/server.key
     DESTINATION "${YB_OD_TEST_OUTPUT_DIR}/machinarium")

include_directories("${PROJECT_SOURCE_DIR}/")
include_directories("${PROJECT_SOURCE_DIR}/sources/")
include_directories("${PROJECT_BINARY_DIR}/")
include_directories("${PROJECT_SOURCE_DIR}/test")
include_directories("${PROJECT_BINARY_DIR}/test")

add_executable(${od_test_binary} ${od_test_src})
add_dependencies(${od_test_binary} build_libs ${od_binary})
# YB: register with ctest, under the names that yugabyte-db's ADD_YB_TEST uses
set_target_properties(${od_test_binary} PROPERTIES
                      RUNTIME_OUTPUT_DIRECTORY "${YB_OD_TEST_OUTPUT_DIR}")
if(NOT "${YB_OD_TEST_DEPENDENCIES}" STREQUAL "")
    add_dependencies(${od_test_binary} ${YB_OD_TEST_DEPENDENCIES})
endif()
add_custom_target(odyssey_${od_test_binary} DEPENDS ${od_test_binary})
add_test(odyssey_${od_test_binary} ${YB_OD_TEST_COMMAND}
         "${YB_OD_TEST_OUTPUT_DIR}/${od_test_binary}")

if(THREADS_HAVE_PTHREAD_ARG)
    set_property(TARGET ${od_test_binary} PROPERTY COMPILE_OPTIONS "-pthread")
    set_property(TARGET ${od_test_binary} PROPERTY INTERFACE_COMPILE_OPTIONS "-pthread")
endif()
# YB: Most of odyssey/test_*.c check only with assert(), which release builds
# compile out. This has to follow the set_property() above, which replaces the
# list of options.
target_compile_options(${od_test_binary} PRIVATE -UNDEBUG)

target_link_libraries(${od_test_binary} ${od_libraries} ${CMAKE_THREAD_LIBS_INIT} m
                      ${YB_OD_TEST_REPORTER_LIBRARIES}) # YB

if (BUILD_COMPRESSION)
    target_link_libraries(${od_test_binary} ${compression_libraries})
endif()
