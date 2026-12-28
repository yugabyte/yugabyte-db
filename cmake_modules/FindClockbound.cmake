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

# clockbound is built from Rust, and its archive carries Rust's compiler_builtins, which defines
# libm functions (cbrt, sqrt, fma, fmod, floor, ...) as weak symbols.  In a static link (the LTO
# release yb-server), an object's weak definition beats libm.so, so YSQL backend code linked into
# the tablet server would call Rust's versions while the postgres process calls glibc's.  They
# differ: Rust's cbrt is correctly rounded and glibc's is not, so a pushed-down cbrt() disagreed
# with PostgreSQL in the last bit (#33911).  Link a copy of the archive with those symbols made
# local, so that every libm call outside clockbound resolves to libm.
function(yb_localize_clockbound_libm_symbols)
  if(APPLE OR NOT CLOCKBOUND_STATIC_LIB)
    return()
  endif()
  find_program(YB_CLOCKBOUND_NM NAMES llvm-nm nm
    HINTS "$ENV{YB_CLANG_PREFIX}/bin" NO_CACHE)
  find_program(YB_CLOCKBOUND_OBJCOPY NAMES llvm-objcopy objcopy
    HINTS "$ENV{YB_CLANG_PREFIX}/bin" NO_CACHE)
  if(NOT YB_CLOCKBOUND_NM OR NOT YB_CLOCKBOUND_OBJCOPY)
    message(FATAL_ERROR "nm and objcopy are needed to localize libm symbols in "
                        "${CLOCKBOUND_STATIC_LIB}")
  endif()

  set(libm_name_re "^(acosh?|asinh?|atan2?|atanh|cbrt|ceil|copysign|cosh?|erfc?|exp|exp2|expm1")
  string(APPEND libm_name_re "|fabs|fdim|floor|fma|fmax|fmaximum|fmaximum_num|fmin|fminimum")
  string(APPEND libm_name_re "|fminimum_num|fmod|frexp|hypot|ilogb|j0|j1|jn|ldexp|lgamma")
  string(APPEND libm_name_re "|lgamma_r|log|log10|log1p|log2|logb|modf|nextafter|pow|remainder")
  string(APPEND libm_name_re "|remquo|rint|round|roundeven|scalbn|sincos|sinh?|sqrt|tanh?|tgamma")
  string(APPEND libm_name_re "|trunc|y0|y1|yn)(f|l|f16|f128)?$")

  # Prints the weak libm-named symbols defined in an archive into out_var.
  function(list_weak_libm_symbols archive out_var)
    execute_process(
      COMMAND "${YB_CLOCKBOUND_NM}" --defined-only "${archive}"
      OUTPUT_VARIABLE nm_output
      ERROR_QUIET
      RESULT_VARIABLE nm_result)
    if(NOT nm_result EQUAL 0)
      message(FATAL_ERROR "${YB_CLOCKBOUND_NM} failed on ${archive}")
    endif()
    string(REGEX MATCHALL "[ \t][Ww] [A-Za-z0-9_]+" weak_defs "${nm_output}")
    set(names)
    foreach(def IN LISTS weak_defs)
      string(REGEX REPLACE "^[ \t][Ww] " "" name "${def}")
      if(name MATCHES "${libm_name_re}")
        list(APPEND names "${name}")
      endif()
    endforeach()
    list(REMOVE_DUPLICATES names)
    set(${out_var} "${names}" PARENT_SCOPE)
  endfunction()

  set(out_dir "${CMAKE_BINARY_DIR}/clockbound")
  set(out_lib "${out_dir}/libclockbound.a")
  if(CLOCKBOUND_STATIC_LIB STREQUAL out_lib)
    return()
  endif()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CLOCKBOUND_STATIC_LIB}")
  if(NOT EXISTS "${out_lib}" OR "${CLOCKBOUND_STATIC_LIB}" IS_NEWER_THAN "${out_lib}")
    list_weak_libm_symbols("${CLOCKBOUND_STATIC_LIB}" libm_symbols)
    file(MAKE_DIRECTORY "${out_dir}")
    list(JOIN libm_symbols "\n" symbols_text)
    file(WRITE "${out_dir}/localized_symbols.txt" "${symbols_text}\n")
    execute_process(
      COMMAND "${YB_CLOCKBOUND_OBJCOPY}" "--localize-symbols=${out_dir}/localized_symbols.txt"
              "${CLOCKBOUND_STATIC_LIB}" "${out_lib}"
      RESULT_VARIABLE objcopy_result)
    if(NOT objcopy_result EQUAL 0)
      file(REMOVE "${out_lib}")
      message(FATAL_ERROR "${YB_CLOCKBOUND_OBJCOPY} failed on ${CLOCKBOUND_STATIC_LIB}")
    endif()
    list_weak_libm_symbols("${out_lib}" remaining)
    if(remaining)
      file(REMOVE "${out_lib}")
      message(FATAL_ERROR "libm symbols still exported by ${out_lib}: ${remaining}")
    endif()
    list(LENGTH libm_symbols num_symbols)
    message("Localized ${num_symbols} libm symbols of ${CLOCKBOUND_STATIC_LIB} in ${out_lib}")
  endif()
  set(CLOCKBOUND_STATIC_LIB "${out_lib}" PARENT_SCOPE)
endfunction()

yb_localize_clockbound_libm_symbols()

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(CLOCKBOUND REQUIRED_VARS
  CLOCKBOUND_STATIC_LIB CLOCKBOUND_INCLUDE_DIR)
