cmake_minimum_required(VERSION 3.10)

project(odyssey C)

# YB: The interface between the pooler and whoever builds it.
#
# Only YB_OD_PG_TLS_BACKEND_SOURCE and what that file needs to compile have to be
# set. With the defaults for the rest, as when this directory is the top-level
# project, the pooler is built standalone against the PostgreSQL of YB_OD_PG_CONFIG;
# scripts/build-standalone.sh does that. A project that embeds this directory sets
# them before its add_subdirectory(), see yb_setup_odyssey() in yugabyte-db's
# cmake_modules/YugabyteFunctions.cmake.
#
# The headers shared with PostgreSQL and the tserver always come from the sibling
# directory ../protocol, which therefore has to be there in a standalone build too.
#
# PostgreSQL:
#   YB_OD_PG_CONFIG            pg_config of the install that provides the headers
#                              and libraries. Default: pg_config from PATH.
#   POSTGRESQL_LIBRARY         libpgcommon. If set, pg_config is not used, and the
#                              next three have to be set as well.
#   POSTGRESQL_LIBPGPORT       libpgport
#   POSTGRESQL_INCLUDE_DIR     server headers
#   PQ_LIBRARY                 libpq
#   YB_OD_PQ_INCLUDE_DIR       directory of libpq-fe.h, if not already searched
#
# Host product's implementation of sources/yb_host_platform.h:
#   YB_OD_PLATFORM_SOURCES     Has to define every function of that header, most
#                              importantly yb_host_server_password(), which provides
#                              the password for logging in to the server.
#                              Default: yb_host_platform.c. It provides no password, so
#                              a pooler built with it refuses to start.
#   YB_OD_PLATFORM_LIBRARIES   libraries these sources need
#
# PostgreSQL's TLS backend, which builds the client-facing SSL_CTX. Required. It
# takes a be-secure-openssl.c that supports YB_CONN_MGR: YugabyteDB's, or a stock
# one with the patch in ../core-api, which build-standalone.sh --pg-source applies.
# The be-secure-common.c in the same directory is compiled too, with the same
# settings.
#   YB_OD_PG_TLS_BACKEND_SOURCE        path of be-secure-openssl.c
#   YB_OD_PG_TLS_BACKEND_DEFINITIONS   compile definitions, for these files only.
#                                      Has to include YB_CONN_MGR=1.
#   YB_OD_PG_TLS_BACKEND_COMPILE_FLAGS compiler flags (a string), likewise
#   YB_OD_PG_TLS_BACKEND_INCLUDE_DIRS  include directories, likewise
#
# Linking and targets:
#   OD_EXTRA_EXE_LINKER_FLAGS  linker flags (a string)
#   OD_EXTRA_LIBRARIES         libraries to link the pooler with
#   OD_EXTRA_DEPENDENCIES      targets to build before any pooler source
#   OD_BUILD_TESTS             ON builds test/ and stress/, and registers the unit
#                              tests with CTest. Default: OFF.
#   OD_SKIP_PAM                ON leaves out PAM. By default PAM, LDAP and
#                              Prometheus support is built if the library is found.
#
# Unit tests, only used if OD_BUILD_TESTS is ON:
#   YB_OD_TEST_REPORTER_SOURCES   implementation of the yb_od_unit_*() functions of
#                                 test/odyssey_test.h. yb_od_unit_init() has to make
#                                 the machinarium/ directory next to the test binary
#                                 reachable from the working directory.
#                                 test/yb_od_unit.cc is one that reports through
#                                 gtest; it needs C++ enabled.
#                                 Default: test/yb_od_unit_plain.c.
#   YB_OD_TEST_REPORTER_LIBRARIES libraries these sources need
#   YB_OD_TEST_OUTPUT_DIR         directory of the test binary and its certificates.
#                                 Default: test/ in the build directory.
#   YB_OD_TEST_COMMAND            command (a list) that CTest runs, with the path of
#                                 the test binary appended. Default: the binary
#                                 itself.
#   YB_OD_TEST_DEPENDENCIES       targets to build before the test binary

if("${YB_OD_PG_TLS_BACKEND_SOURCE}" STREQUAL "")
    message(FATAL_ERROR "YB_OD_PG_TLS_BACKEND_SOURCE is not set, the pooler needs a be-secure-openssl.c that supports YB_CONN_MGR. scripts/build-standalone.sh --pg-source makes one from a stock PostgreSQL source tree.")
endif()

# YB: Compiler flags of the pooler, machinarium and kiwi, whoever builds them.
# Warnings are errors in every build, standalone or embedded. An embedding
# project's own flags apply as well.
#
# Flags common to C and C++.
# TODO: Add -Werror=strict-prototypes
add_compile_options(
    -Werror
    -Werror=enum-conversion
    -Wformat-nonliteral
    -Wno-missing-field-initializers
    -Wno-unused-but-set-variable
    -Wno-unused-function
    -Wno-unused-parameter
    -Wno-unused-variable
    # This is needed to e.g. have access to pthread_setname_np when including pthread.h.
    -D_GNU_SOURCE)
string(APPEND CMAKE_C_FLAGS " -Wno-strict-prototypes")

if(CMAKE_C_COMPILER_ID MATCHES "Clang")
    add_compile_options(
        -Wno-language-extension-token
        -Wno-shorten-64-to-32
        -Wno-static-in-inline
        -Wno-pointer-bool-conversion
        -Wno-newline-eof)
else()
    # https://gist.githubusercontent.com/mbautin/323dd6fe9c6685377288397d4adf826c/raw
    string(APPEND CMAKE_C_FLAGS " -Wno-incompatible-pointer-types")
endif()
if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
    add_compile_options(-Wno-pedantic)
    if(CMAKE_C_COMPILER_VERSION VERSION_GREATER_EQUAL 12)
        # To work around:
        # https://gist.github.com/mbautin/c4d4193ff1c2c310ff6ed4d8a01bd385
        add_compile_options(-Wno-address)
    endif()
    # TODO: Fix the code and make these two errors again. GCC (seen with 13, -O2)
    # reports them for the memcpy() in od_hba_reload() (sources/hba.c) and for
    # route_oid in yb_handle_oid_pkt_server() (sources/yb_oid_entry.c).
    # yugabyte-db's own GCC build turns both warnings off globally (the second only
    # in fastdebug and release).
    add_compile_options(
        -Wno-error=array-bounds
        -Wno-error=maybe-uninitialized)
endif()

set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} ${OD_EXTRA_EXE_LINKER_FLAGS}")

set(od_binary "odyssey")

# YB: Part of this build, instead of the nested cmake runs of BuildMachinarium
# and BuildKiwi. They come first because subdirectories inherit the flags,
# definitions and include directories set so far, and the ones below are for
# odyssey only.
set(MACHINARIUM_INCLUDE_DIRS "${PROJECT_SOURCE_DIR}/third_party/machinarium/sources")
set(MACHINARIUM_LIBRARIES "machine_library_static")
set(KIWI_INCLUDE_DIRS "${PROJECT_SOURCE_DIR}/third_party/kiwi")
set(KIWI_LIBRARIES "kw_library_static")
set(YB_OD_INCLUDE_DIRS "${PROJECT_SOURCE_DIR}/../protocol")
add_subdirectory(third_party/machinarium)
add_subdirectory(third_party/kiwi)

set(CMAKE_MODULE_PATH ${CMAKE_MODULE_PATH}
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake)

set(CLANGCOMPILERSTANDART gnu11)

set(OD_VERSION_GIT $ENV{VERSION})
if ("${OD_VERSION_GIT}" STREQUAL "")
    execute_process(COMMAND git describe --always
                    OUTPUT_VARIABLE OD_VERSION_GIT
                    RESULT_VARIABLE OD_VERSION_GIT_RESULT
                    OUTPUT_STRIP_TRAILING_WHITESPACE
                    ERROR_QUIET)

    if(NOT "${OD_VERSION_GIT_RESULT}" STREQUAL "0")
        add_definitions(-DOD_VERSION_GIT="unknown")
    else()
        add_definitions(-DOD_VERSION_GIT="${OD_VERSION_GIT}")
    endif()
else()
    add_definitions(-DOD_VERSION_GIT="${OD_VERSION_GIT}")
endif()

set(OD_VERSION_NUMBER $ENV{BUILD_NUMBER})
if ("${OD_VERSION_NUMBER}" STREQUAL "")

    execute_process(COMMAND git rev-list --count HEAD
                    OUTPUT_VARIABLE OD_VERSION_NUMBER
                    RESULT_VARIABLE OD_VERSION_NUMBER_RESULT
                    OUTPUT_STRIP_TRAILING_WHITESPACE
                    ERROR_QUIET)

    if(NOT "${OD_VERSION_NUMBER_RESULT}" STREQUAL "0")
        add_definitions(-DOD_VERSION_NUMBER="unknown")
    else()
        add_definitions(-DOD_VERSION_NUMBER="${OD_VERSION_NUMBER}")
    endif()
else()
    add_definitions(-DOD_VERSION_NUMBER="${OD_VERSION_NUMBER}")
endif()

execute_process(COMMAND ${CMAKE_C_COMPILER} --version
        OUTPUT_VARIABLE OD_COMPILER_VERSION
        RESULT_VARIABLE OD_COMPILER_VERSION_RESULT
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)


set(OD_DEVEL_LVL -1)

if ("${CMAKE_BUILD_TYPE}" STREQUAL "")
        set(CMAKE_BUILD_TYPE "DEBUG")
        set(OD_DEVEL_LVL 1)
endif()
string(TOUPPER "${CMAKE_BUILD_TYPE}" CMAKE_BUILD_TYPE)
if ("${CMAKE_BUILD_TYPE}" STREQUAL "RELEASE")
        set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -std=${CLANGCOMPILERSTANDART} -pedantic -Wall -Wextra -Wstrict-aliasing -g -O2 -pthread -D_GNU_SOURCE")
        set(OD_DEVEL_LVL -1)
elseif("${CMAKE_BUILD_TYPE}" STREQUAL "DEBUG")
        set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -std=${CLANGCOMPILERSTANDART} -pedantic -Wall -Wextra -Wstrict-aliasing -g -O0 -pthread -D_GNU_SOURCE -DLDAP_DBG")
        set(OD_DEVEL_LVL 1)
elseif("${CMAKE_BUILD_TYPE}" STREQUAL "ASAN")
        set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -std=${CLANGCOMPILERSTANDART} -g -fsanitize=address,undefined -fno-sanitize-recover=all -pedantic -Wall -Wextra -Wstrict-aliasing -g -O0 -pthread -D_GNU_SOURCE")
elseif("${CMAKE_BUILD_TYPE}" STREQUAL "TSAN")
        set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -std=${CLANGCOMPILERSTANDART} -g -fsanitize=thread -fno-sanitize-recover=all -pedantic -Wall -Wextra -Wstrict-aliasing -g -O0 -pthread -D_GNU_SOURCE")
endif()

set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CC_FLAGS}")

string(TOLOWER ${CMAKE_BUILD_TYPE} OD_VERSION_BUILD)
add_definitions(-DOD_VERSION_BUILD="${OD_VERSION_BUILD}")

add_definitions(-DYB_SUPPORT_FOUND)

set(CMAKE_THREAD_PREFER_PTHREAD TRUE)
find_package(Threads REQUIRED)

add_custom_target(build_libs)
set(od_libraries "rt")

# YB: what the host product's YB_OD_PLATFORM_SOURCES need, see sources/yb_host_platform.h
list(APPEND od_libraries ${YB_OD_PLATFORM_LIBRARIES})

# debian build
option(BUILD_DEBIAN "Enable Debian Build" OFF)
if (BUILD_DEBIAN)
    include(BuildDebian)
endif()

# postgresql
if("${POSTGRESQL_LIBRARY}" STREQUAL "")
    find_package(PostgreSQL REQUIRED)
endif()

set(od_libraries ${od_libraries} ${POSTGRESQL_LIBRARY} ${POSTGRESQL_LIBPGPORT} ${PQ_LIBRARY})
include_directories(${POSTGRESQL_INCLUDE_DIR} ${YB_OD_PQ_INCLUDE_DIR})

# use BoringSSL or OpenSSL
option(USE_BORINGSSL "Use BoringSSL" OFF)
if (USE_BORINGSSL)
    find_package(BoringSSL REQUIRED)
    if (BORINGSSL_FOUND)
        set(od_ssl ${BORINGSSL_LIBRARIES})
        include_directories(${BORINGSSL_INCLUDE_DIR})
    endif ()
elseif ("${OPENSSL_LIBRARIES}" STREQUAL "")
    find_package(OpenSSL REQUIRED)
    set(od_ssl ${OPENSSL_LIBRARIES})
    include_directories(${OPENSSL_INCLUDE_DIR})
    add_definitions(-DUSE_SSL)
endif ()

# YB: Always call find_package() for PAM and LDAP, even if PAM_LIBRARY or
# LDAP_LIBRARY is already set. Those are cached from an earlier configure, but
# PAM_FOUND and LDAP_FOUND are not: skipping the call would leave them unset and
# silently build the pooler without PAM and LDAP.

# use PAM
if(NOT OD_SKIP_PAM)
    find_package(PAM)
    if (PAM_FOUND)
        set(od_pam ${PAM_LIBRARY})
        include_directories(${PAM_INCLUDE_DIR})
    endif()
    set(od_libraries ${od_libraries} ${od_pam})
endif()

find_package(LDAP)
if (LDAP_FOUND)
    set(od_ldap ${LDAP_LIBRARY})
    include_directories(${LDAP_INCLUDE_DIR})
endif()
set(od_libraries ${od_libraries} ${od_ldap})

# use Prom
find_package(Prom)

if (PROMHTTP_FOUND)
    set(od_promhttp ${PROMHTTP_LIBRARY})
    include_directories(${PROMHTTP_INCLUDE_DIR})
endif()

set(od_libraries ${od_libraries} ${od_promhttp})


if (PROM_FOUND)
    set(od_prom ${PROM_LIBRARY})
    include_directories(${PROM_INCLUDE_DIR})
endif()

set(od_libraries ${od_libraries} ${od_prom})

#scram

set(USE_SCRAM ON)

if (USE_SCRAM)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -DUSE_SCRAM")
endif()

#compression
option(OD_BUILD_COMPRESSION "Build with compression support" OFF)
if(OD_BUILD_COMPRESSION)
    set(compression_libraries "")
    add_definitions(-DMM_BUILD_COMPRESSION)
    # use zstd
    find_package(Zstd)
    if(ZSTD_FOUND)
        include_directories(${ZSTD_INCLUDE_DIR})
        set(compression_libraries ${compression_libraries} ${ZSTD_LIBRARY})
        add_definitions(-DMM_HAVE_ZSTD)
    endif()

    # use zlib
    find_package(ZLIB)
    if(ZLIB_FOUND)
        include_directories(${ZLIB_INCLUDE_DIRS})
        set(compression_libraries ${compression_libraries} ${ZLIB_LIBRARIES})
        add_definitions(-DMM_HAVE_ZLIB)
    endif()
endif()

# machinarium
if("${MACHINARIUM_LIBRARIES}" STREQUAL "")
    include(BuildMachinarium)
    build_machinarium()
endif()
# YB: The be-secure-common.c in machinarium calls into libpgcommon, which calls into
# libpgport. Set here because these libraries may not have been looked up yet when
# machinarium is added. Not target_link_libraries(), which before CMake 3.13 takes
# only targets of the same directory.
set_property(TARGET machine_library_static APPEND PROPERTY
             INTERFACE_LINK_LIBRARIES ${POSTGRESQL_LIBRARY} ${POSTGRESQL_LIBPGPORT})
set(od_libraries ${od_libraries} ${MACHINARIUM_LIBRARIES} ${od_ssl} "dl")
include_directories(${MACHINARIUM_INCLUDE_DIRS})

# kiwi
if("${KIWI_LIBRARIES}" STREQUAL "")
    include(BuildKiwi)
    build_kiwi()
endif()
set(od_libraries ${od_libraries} ${KIWI_LIBRARIES})
include_directories(${KIWI_INCLUDE_DIRS})

# YB: headers shared with Postgres and the tserver; kiwi includes one of them too
include_directories("${YB_OD_INCLUDE_DIRS}")

message(STATUS "")
message(STATUS "Odyssey (version: ${OD_VERSION_NUMBER}-${OD_VERSION_GIT}-${OD_VERSION_BUILD})")
message(STATUS "")
message(STATUS "using compiler:         ${CMAKE_C_COMPILER} version
${OD_COMPILER_VERSION}")
message(STATUS "c lang standart:        ${CLANGCOMPILERSTANDART}")
message(STATUS "                                                                          ")
message(STATUS "CMAKE_BUILD_TYPE:       ${CMAKE_BUILD_TYPE}")
message(STATUS "BUILD_DEBIAN:           ${BUILD_DEBIAN}")
message(STATUS "POSTGRESQL_INCLUDE_DIR: ${POSTGRESQL_INCLUDE_DIR}")
message(STATUS "POSTGRESQL_LIBRARY:     ${POSTGRESQL_LIBRARY}")
message(STATUS "POSTGRESQL_LIBPGPORT:   ${POSTGRESQL_LIBPGPORT}")
message(STATUS "PG_VERSION_NUM:         ${PG_VERSION_NUM}")
message(STATUS "PQ_LIBRARY:             ${PQ_LIBRARY}")
message(STATUS "PG_TLS_BACKEND_SOURCE:  ${YB_OD_PG_TLS_BACKEND_SOURCE}")
message(STATUS "USE_BORINGSSL:          ${USE_BORINGSSL}")
message(STATUS "BORINGSSL_ROOT_DIR:     ${BORINGSSL_ROOT_DIR}")
message(STATUS "BORINGSSL_INCLUDE_DIR:  ${BORINGSSL_INCLUDE_DIR}")
message(STATUS "OPENSSL_VERSION:        ${OPENSSL_VERSION}")
message(STATUS "OPENSSL_ROOT_DIR:       ${OPENSSL_ROOT_DIR}")
message(STATUS "OPENSSL_INCLUDE_DIR:    ${OPENSSL_INCLUDE_DIR}")
message(STATUS "OPENSSL_LIBRARIES:      ${OPENSSL_LIBRARIES}")

if (PAM_FOUND)
    message(STATUS "PAM_LIBRARY:            ${PAM_LIBRARY}")
    message(STATUS "PAM_INCLUDE_DIR:        ${PAM_INCLUDE_DIR}")
endif()


message(STATUS "USE_SCRAM:              ${USE_SCRAM}")


message(STATUS "BUILD_COMPRESSION:      ${BUILD_COMPRESSION}")
if (BUILD_COMPRESSION)
    message(STATUS "ZSTD_INCLUDE_DIR:       ${ZSTD_INCLUDE_DIR}")
    message(STATUS "ZSTD_LIBRARY:           ${ZSTD_LIBRARY}")
    message(STATUS "ZLIB_INCLUDE_DIRS:      ${ZLIB_INCLUDE_DIRS}")
    message(STATUS "ZLIB_LIBRARIES:         ${ZLIB_LIBRARIES}")
endif()

    message(STATUS "LDAP_SUPPORT:           ${LDAP_FOUND}")
if (LDAP_FOUND)
    message(STATUS "LDAP_LIBRARY:           ${LDAP_LIBRARY}")
    message(STATUS "LDAP_INCLUDE_DIR:       ${LDAP_INCLUDE_DIR}")
endif()

add_subdirectory(sources)
if(OD_BUILD_TESTS) # YB
    enable_testing()
    add_subdirectory(test)
    add_subdirectory(stress)
endif()
