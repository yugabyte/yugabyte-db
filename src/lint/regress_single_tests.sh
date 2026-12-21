#!/usr/bin/env bash
#
# Copyright (c) YugabyteDB, Inc.
#
# Licensed under the Apache License, Version 2.0 (the "License"); you may not
# use this file except in compliance with the License. You may obtain a copy of
# the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
# WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the
# License for the specific language governing permissions and limitations under
# the License.
#
# Linter for yb_single_tests files: the upstream tests of a directory that
# org.yb.pgsql.TestPgRegressSingle runs one per cluster.  Each line is
# "<test> [<setup test>,...]".
set -u

. "${BASH_SOURCE%/*}/common.sh"

dir=$(dirname "$1")

report() {
  echo "error:$1:$2:$lineno:$line"
}

test_exists() {
  [ -f "$dir/sql/$1.sql" ] || [ -f "$dir/specs/$1.spec" ] || [ -f "$dir/input/$1.source" ]
}

expected_exists() {
  compgen -G "$dir/expected/$1.out" >/dev/null \
    || compgen -G "$dir/expected/$1_[0-9].out" >/dev/null \
    || [ -f "$dir/output/$1.source" ]
}

# TestPgRegressSingle reads yb_single_tests only in these directories.
case "$dir" in
  src/postgres/src/test/regress|src/postgres/src/test/isolation) ;;
  src/postgres/src/pl/plpgsql/src) ;;
  src/postgres/contrib/*/*|src/postgres/src/test/modules/*/*) dir= ;;
  src/postgres/contrib/*|src/postgres/src/test/modules/*) ;;
  *) dir= ;;
esac
if [ -z "$dir" ]; then
  lineno=1 line=$(head -n 1 "$1")
  report misplaced_file "TestPgRegressSingle only reads this file in src/test/regress,"\
" src/test/isolation, src/pl/plpgsql/src, contrib/<ext> or src/test/modules/<mod>"
  exit
fi

seen=""
lineno=0
while IFS= read -r line || [ -n "$line" ]; do
  lineno=$((lineno + 1))
  if [[ "$line" =~ ^[[:space:]]*(#|$) ]]; then
    continue
  fi
  read -r -a fields <<<"$line"
  if [ "${#fields[@]}" -gt 2 ]; then
    report line_format 'Should be formatted "<test> [<setup>,...]"'
    continue
  fi
  test=${fields[0]}
  if grep -qxF "$test" <<<"$seen"; then
    report duplicate_test "Already listed above"
  fi
  seen+="$test"$'\n'
  if ! test_exists "$test"; then
    report missing_test "No sql/, specs/ or input/ file for $test"
  elif ! expected_exists "$test"; then
    report missing_expected "No expected output for $test"
  fi
  if [ "${#fields[@]}" -eq 2 ]; then
    IFS=, read -r -a setup_tests <<<"${fields[1]}"
    for setup_test in "${setup_tests[@]}"; do
      if ! test_exists "$setup_test"; then
        report missing_setup_test "No sql/, specs/ or input/ file for $setup_test"
      fi
    done
  fi
  # A test listed here runs on its own; one also in a schedule, as itself or as a yb.port copy,
  # would run twice.
  for schedule in "$dir"/yb_*schedule; do
    if [ -f "$schedule" ] \
        && grep -qxF -e "test: $test" -e "test: yb.port.$test" "$schedule"; then
      report also_in_schedule "Remove it from $(basename "$schedule") or from this file"
    fi
  done
done <"$1"
