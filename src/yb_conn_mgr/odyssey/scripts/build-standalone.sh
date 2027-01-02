#!/usr/bin/env bash

# Copyright (c) YugabyteDB, Inc.
#
# Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
# in compliance with the License.  You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software distributed under the License
# is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
# or implied.  See the License for the specific language governing permissions and limitations under
# the License.

# Builds the pooler against an installed Postgres, without the rest of YugabyteDB.

set -euo pipefail

odyssey_dir=$( cd "$( dirname "${BASH_SOURCE[0]}" )/.." && pwd )
readonly odyssey_dir

print_usage() {
  cat <<EOT
Usage: ${0##*/} [<options>]
Options:
  --pg-config <path>
    pg_config of the Postgres to build against. Default: pg_config from PATH.
  --pg-source <dir>
    Source tree of that Postgres version, for the TLS code that the pooler compiles. Only
    src/backend/libpq/be-secure-openssl.c and be-secure-common.c are used. They are copied to the
    build directory, and the patches in src/yb_conn_mgr/core-api are applied to the copies.
    Required, unless the YB_OD_PG_TLS_BACKEND_* variables are passed with -D.
  --build-dir <dir>
    Default: $odyssey_dir/build
  --build-type <type>
    CMAKE_BUILD_TYPE. Default: release.
  -j <n>
    Number of parallel compile jobs. Default: the number of CPUs.
  --test
    Also build the unit tests and the stress tool, and run the unit tests.
  -D<variable>=<value>
    Passed to cmake. See the top of $odyssey_dir/CMakeLists.txt for the variables.
  -h, --help
    Show this help.
EOT
}

pg_config=pg_config
yb_pg_source=
build_dir=$odyssey_dir/build
build_type=release
jobs=$( getconf _NPROCESSORS_ONLN )
cmake_args=( -S "$odyssey_dir" )
run_tests=false
yb_has_tls_backend=false

while [[ $# -gt 0 ]]; do
  case $1 in
    --pg-config|--pg-source|--build-dir|--build-type|-j)
      if [[ $# -lt 2 ]]; then
        echo "$1 needs a value" >&2
        exit 1
      fi
      case $1 in
        --pg-config) pg_config=$2 ;;
        --pg-source) yb_pg_source=$2 ;;
        --build-dir) build_dir=$2 ;;
        --build-type) build_type=$2 ;;
        -j) jobs=$2 ;;
      esac
      shift
    ;;
    --test)
      run_tests=true
    ;;
    -D?*)
      cmake_args+=( "$1" )
      if [[ $1 =~ ^-DYB_OD_PG_TLS_BACKEND_SOURCE(:[A-Z]+)?=. ]]; then
        yb_has_tls_backend=true
      fi
    ;;
    -h|--help)
      print_usage
      exit 0
    ;;
    *)
      echo "Unknown option: $1" >&2
      print_usage >&2
      exit 1
  esac
  shift
done

if ! pg_config_path=$( command -v "$pg_config" ); then
  echo "'$pg_config' not found, use --pg-config <path>" >&2
  exit 1
fi
# cmake runs pg_config from the build directory, so a relative path would not work.
pg_config_path=$( cd "$( dirname "$pg_config_path" )" && pwd )/$( basename "$pg_config_path" )

if [[ -n $yb_pg_source && $yb_has_tls_backend == "true" ]]; then
  echo "Use either --pg-source or -DYB_OD_PG_TLS_BACKEND_SOURCE, not both" >&2
  exit 1
fi
if [[ -z $yb_pg_source && $yb_has_tls_backend == "false" ]]; then
  echo "The pooler compiles Postgres's TLS code, which an installed Postgres does not include." \
       "Use --pg-source <source tree of the same Postgres version>" >&2
  exit 1
fi

# Makes the be-secure-openssl.c and be-secure-common.c to compile from those in $yb_pg_source, and
# adds the cmake arguments for them.
yb_prepare_tls_backend() {
  local yb_pg_version
  yb_pg_version=$( "$pg_config_path" --version )
  if [[ ! $yb_pg_version =~ ^PostgreSQL\ ([0-9]+) ]]; then
    echo "Cannot tell the major version of '$yb_pg_version'" >&2
    exit 1
  fi
  local yb_patch_dir=$odyssey_dir/../core-api/pg${BASH_REMATCH[1]}
  if [[ ! -d $yb_patch_dir ]]; then
    echo "No patches for $yb_pg_version: $yb_patch_dir does not exist" >&2
    exit 1
  fi

  # From scratch each time, because a patch does not apply twice.
  local yb_tls_backend_dir=$build_dir/yb_pg_tls_backend
  local yb_libpq_dir=src/backend/libpq
  rm -rf "$yb_tls_backend_dir"
  mkdir -p "$yb_tls_backend_dir/$yb_libpq_dir"
  # cmake needs an absolute path below.
  yb_tls_backend_dir=$( cd "$yb_tls_backend_dir" && pwd )
  local yb_file
  for yb_file in be-secure-openssl.c be-secure-common.c; do
    if [[ ! -f $yb_pg_source/$yb_libpq_dir/$yb_file ]]; then
      echo "$yb_pg_source is not a Postgres source tree: it has no $yb_libpq_dir/$yb_file" >&2
      exit 1
    fi
    cp "$yb_pg_source/$yb_libpq_dir/$yb_file" "$yb_tls_backend_dir/$yb_libpq_dir/"
  done

  local yb_patch_file
  for yb_patch_file in "$yb_patch_dir"/*.patch; do
    if ! patch --batch --forward -p1 -d "$yb_tls_backend_dir" <"$yb_patch_file"; then
      echo "$yb_patch_file does not apply to $yb_pg_source. That has to be the source of" \
           "$yb_pg_version; if it is, the patch needs an update, see" \
           "src/yb_conn_mgr/core-api/README.md" >&2
      exit 1
    fi
  done

  cmake_args+=(
    "-DYB_OD_PG_TLS_BACKEND_SOURCE=$yb_tls_backend_dir/$yb_libpq_dir/be-secure-openssl.c"
    "-DYB_OD_PG_TLS_BACKEND_DEFINITIONS=YB_CONN_MGR=1"
    "-DYB_OD_PG_TLS_BACKEND_INCLUDE_DIRS=$( "$pg_config_path" --includedir-server )"
  )
}

if [[ -n $yb_pg_source ]]; then
  yb_prepare_tls_backend
fi

cmake_args+=(
  -B "$build_dir"
  "-DYB_OD_PG_CONFIG=$pg_config_path"
  "-DCMAKE_BUILD_TYPE=$build_type"
)
target=odyssey
if [[ $run_tests == "true" ]]; then
  cmake_args+=( -DOD_BUILD_TESTS=ON )
  target=all
fi
cmake "${cmake_args[@]}"
cmake --build "$build_dir" --target "$target" -j "$jobs"

echo "Built $build_dir/sources/odyssey against $( "$pg_config_path" --version )"

if [[ $run_tests == "true" ]]; then
  # Not ctest --test-dir, which needs CMake 3.20.
  cd "$build_dir"
  ctest --output-on-failure
fi
