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
build_dir=$odyssey_dir/build
build_type=release
jobs=$( getconf _NPROCESSORS_ONLN )
cmake_args=( -S "$odyssey_dir" )
run_tests=false

while [[ $# -gt 0 ]]; do
  case $1 in
    --pg-config|--build-dir|--build-type|-j)
      if [[ $# -lt 2 ]]; then
        echo "$1 needs a value" >&2
        exit 1
      fi
      case $1 in
        --pg-config) pg_config=$2 ;;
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
