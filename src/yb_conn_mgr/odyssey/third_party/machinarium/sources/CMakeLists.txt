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
    compression.c
    # mm_tls_get_context() builds the server SSL_CTX through be_tls_init();
    # The definition lives in this archive so that every consumer resolves
    # it without linking the odyssey executable (like odyssey_test and
    # odyssey_stress). The Postgres symbols this file needs come from
    # yb_pg_tls_link_support.h, which in turn reads mm_io_t/mm_tls_t internals,
    # so the two archives would be mutually undefined.
    "${YB_OD_PG_TLS_BACKEND_SOURCE}"
    # The functions be-secure-openssl.c needs from be-secure-common.c.
    yb_pg_tls_backend_common.c)

add_library(machine_library_static STATIC ${machine_src})
set_target_properties(machine_library_static PROPERTIES OUTPUT_NAME ${machine_library})
# Scope the Postgres include path to these files rather than to the whole
# target: It's required to include postgres.h, libpq/libpq.h and generated
# pg_config*.h. yb_pg_tls_include holds the header that both files take
# ereport() from.
set(YB_PG_TLS_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/yb_pg_tls_include")
set_source_files_properties(
    "${YB_OD_PG_TLS_BACKEND_SOURCE}"
    PROPERTIES
        COMPILE_DEFINITIONS "${YB_OD_PG_TLS_BACKEND_DEFINITIONS}"
        COMPILE_FLAGS "${YB_OD_PG_TLS_BACKEND_COMPILE_FLAGS}"
        INCLUDE_DIRECTORIES "${YB_OD_PG_TLS_BACKEND_INCLUDE_DIRS};${YB_PG_TLS_INCLUDE_DIR}")
# yb_pg_tls_backend_common.c also includes be-secure-common.c, which is next to
# be-secure-openssl.c.
get_filename_component(yb_pg_tls_backend_dir "${YB_OD_PG_TLS_BACKEND_SOURCE}" DIRECTORY)
set_source_files_properties(
    yb_pg_tls_backend_common.c
    PROPERTIES
        COMPILE_DEFINITIONS "${YB_OD_PG_TLS_BACKEND_DEFINITIONS}"
        COMPILE_FLAGS "${YB_OD_PG_TLS_BACKEND_COMPILE_FLAGS}"
        INCLUDE_DIRECTORIES "${YB_OD_PG_TLS_BACKEND_INCLUDE_DIRS};${YB_PG_TLS_INCLUDE_DIR};${yb_pg_tls_backend_dir}")
# Both files read generated headers from postgres_build/src/include
# (pg_config*.h, catalog/pg_*_d.h, utils/errcodes.h, storage/lwlocknames.h) that
# only exist once the postgres target has run.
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
