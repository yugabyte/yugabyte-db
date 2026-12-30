set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wall -Wextra")

set(machine_library machinarium)
set(machine_src
    thread.c
    pg_rand48.c
    lrand48.c
    loop.c
    clock.c
    socket.c
    epoll.c
    context_stack.c
    context.c
    coroutine.c
    coroutine_cache.c
    scheduler.c
    call.c
    signal_mgr.c
    event_mgr.c
    machine.c
    mm.c
    machine_mgr.c
    msg_cache.c
    msg.c
    channel_fast.c
    channel.c
    channel_api.c
    task_mgr.c
    tls.c
    io.c
    iov.c
    close.c
    connect.c
    bind.c
    eventfd.c
    cond.c
    read.c
    write.c
    accept.c
    shutdown.c
    dns.c
    wait_list.c
    zpq_stream.c
    compression.c)

# YB: mm_tls_get_context() builds the server SSL_CTX through be_tls_init() when
# the host product passes the Postgres file that defines it.
# The definition lives in this archive so that every consumer resolves
# it without linking the odyssey executable (like odyssey_test and
# odyssey_stress). The Postgres symbols this file needs come from
# yb_pg_tls_link_support.h, which in turn reads mm_io_t/mm_tls_t internals,
# so the two archives would be mutually undefined.
if(NOT "${OD_PG_TLS_BACKEND_SOURCE}" STREQUAL "")
    set(YB_HAVE_PG_TLS_BACKEND 1) # for build.h
    list(APPEND machine_src "${OD_PG_TLS_BACKEND_SOURCE}")
    # Scope the Postgres include path to this one file rather than to the whole
    # target.
    set_source_files_properties(
        "${OD_PG_TLS_BACKEND_SOURCE}"
        PROPERTIES
            COMPILE_DEFINITIONS "${OD_PG_TLS_BACKEND_DEFINITIONS}"
            COMPILE_FLAGS "${OD_PG_TLS_BACKEND_COMPILE_FLAGS}"
            INCLUDE_DIRECTORIES "${OD_PG_TLS_BACKEND_INCLUDE_DIRS}")
endif()

add_library(machine_library_static STATIC ${machine_src})
set_target_properties(machine_library_static PROPERTIES OUTPUT_NAME ${machine_library})
if(NOT "${OD_EXTRA_DEPENDENCIES}" STREQUAL "") # YB
    add_dependencies(machine_library_static ${OD_EXTRA_DEPENDENCIES})
endif()

if (BUILD_COMPRESSION)
    target_link_libraries(machine_library_static ${compression_libraries})
endif()

if (BUILD_SHARED)
    add_library(machine_library_shared SHARED ${machine_src})
    set_target_properties(machine_library_shared PROPERTIES OUTPUT_NAME ${machine_library})
    target_link_libraries(machine_library_shared ${machine_libraries} m rt)
endif()

target_link_libraries(machine_library_static ${mm_libraries})

configure_file("build.h.cmake" "build.h")
