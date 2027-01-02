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

# Checks that a standalone build of the pooler refuses to start when it has to:
# - default: built with the default yb_host_platform.c, which provides no server password.
# - test-host-platform: built with yb_test_host_platform.c. A TLS setting that Postgres' TLS code
#   rejects. The password is checked first, so a default build does not get this far.

set -euo pipefail

if [[ $# -ne 2 || ! $1 =~ ^(default|test-host-platform)$ ]]; then
  echo "Usage: ${0##*/} default|test-host-platform <odyssey binary>" >&2
  exit 1
fi
build_kind=$1
odyssey=$2

conf=$( mktemp )
trap 'rm -f "$conf"' EXIT

# Args: the expected error message, the lines to add to the listen section.
expect_refusal() {
  local expected=$1
  local listen_options=$2
  cat >"$conf" <<EOT
log_format "%l %m\n"
log_to_stdout yes
listen {
  host "127.0.0.1"
  port 6432
  $listen_options
}
storage "postgres_server" {
  type "remote"
  host "127.0.0.1"
  port 5432
}
database default {
  user default {
    authentication "none"
    storage "postgres_server"
    pool "session"
  }
}
EOT
  local output
  local status=0
  # The timeout is for a pooler that wrongly starts.
  output=$( timeout 30 "$odyssey" "$conf" 2>&1 ) || status=$?
  if [[ $status -ne 1 || $output != *"$expected"* ]]; then
    echo "With '$listen_options': exit status $status, expected 1 and '$expected'. Output:" >&2
    echo "$output" >&2
    exit 1
  fi
  echo "Refused to start, as expected: $expected"
}

if [[ $build_kind == "default" ]]; then
  expect_refusal "the host platform returned no server password, refusing to start" ""
  exit
fi

# The part after "could not create SSL context" comes from be_tls_init().
expect_refusal \
  'could not create SSL context: could not load server certificate file "/nonexistent/server.crt"' \
  'tls "require" tls_cert_file "/nonexistent/server.crt"'
