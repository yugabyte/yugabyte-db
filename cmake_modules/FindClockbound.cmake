# - Find clockbound (clockbound.h, libclockbound.a)
# This module defines
#  CLOCKBOUND_INCLUDE_DIR, directory containing headers
#  CLOCKBOUND_STATIC_LIB, path to clockbound's static library
#  CLOCKBOUND_FOUND, whether clockbound has been found

#
# Copyright (c) YugabyteDB, Inc.
#
# Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
# in compliance with the License. You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software distributed under the License
# is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
# or implied. See the License for the specific language governing permissions and limitations
# under the License.
#

find_path(CLOCKBOUND_INCLUDE_DIR clockbound.h
  # make sure we don't accidentally pick up a different version
  NO_CMAKE_SYSTEM_PATH
  NO_SYSTEM_ENVIRONMENT_PATH)

# The AWS clockbound source exports both shared and static lib.
# Use a static lib to simplify packaging.
#
# Moreover, this lib is exported using a C interface. This means that
# the exported symbols in clockbound.h are not name mangled.
# Wrap clockbound.h in extern "C" before use in C++.
find_library(CLOCKBOUND_STATIC_LIB libclockbound.a
  NO_CMAKE_SYSTEM_PATH
  NO_SYSTEM_ENVIRONMENT_PATH)

# clockbound is built from Rust, and its archive also exports the Rust runtime, including weak
# copies of libm functions (cbrt, sqrt, fma, fmod, ...).  In a static link (the LTO release
# yb-server), an object's weak definition beats libm.so, so YSQL backend code linked into the tablet
# server would call Rust's versions while the postgres process calls glibc's.  They differ: Rust's
# cbrt is correctly rounded and glibc's is not, so a pushed-down cbrt() disagreed with PostgreSQL in
# the last bit (#33911).  Merge the archive into one object that exports only the clockbound
# functions we call, and link that instead.
function(yb_export_only_clockbound_api)
  if(APPLE OR NOT CLOCKBOUND_STATIC_LIB)
    return()
  endif()
  set(find_args HINTS "$ENV{YB_LLVM_TOOLCHAIN_DIR}/bin" NO_CACHE REQUIRED)
  find_program(ld NAMES ld.lld ld ${find_args})
  find_program(objcopy NAMES llvm-objcopy objcopy ${find_args})
  find_program(ar NAMES llvm-ar ar ${find_args})

  set(out_dir "${CMAKE_BINARY_DIR}/clockbound")
  set(out_lib "${out_dir}/libclockbound.a")
  set(obj "${out_dir}/clockbound.o")
  file(MAKE_DIRECTORY "${out_dir}")
  file(REMOVE "${out_lib}.tmp")
  execute_process(
    COMMAND "${ld}" -r --whole-archive "${CLOCKBOUND_STATIC_LIB}" -o "${obj}"
    COMMAND_ERROR_IS_FATAL ANY)
  execute_process(
    COMMAND "${objcopy}" --keep-global-symbol=clockbound_open --keep-global-symbol=clockbound_now
            --keep-global-symbol=clockbound_close "${obj}"
    COMMAND_ERROR_IS_FATAL ANY)
  execute_process(
    COMMAND "${ar}" rcsD "${out_lib}.tmp" "${obj}"
    COMMAND_ERROR_IS_FATAL ANY)
  # This runs at every configure; an unchanged library must not cause a relink.
  file(COPY_FILE "${out_lib}.tmp" "${out_lib}" ONLY_IF_DIFFERENT)
  file(REMOVE "${out_lib}.tmp" "${obj}")

  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CLOCKBOUND_STATIC_LIB}")
  set(CLOCKBOUND_STATIC_LIB "${out_lib}" PARENT_SCOPE)
endfunction()

yb_export_only_clockbound_api()

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(CLOCKBOUND REQUIRED_VARS
  CLOCKBOUND_STATIC_LIB CLOCKBOUND_INCLUDE_DIR)
