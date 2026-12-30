#!/usr/bin/env bash
#
# Copyright 2026 YugabyteDB, Inc. and Contributors
#
# Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
# may not use this file except in compliance with the License. You
# may obtain a copy of the License at
#
# https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt

# Tests the yb_platform_backup.sh helpers that need no database. Needs GNU tar (gtar on macOS).
#
#   bash managed/devops/bin/yb_platform_backup_test.sh
#
# Exit 0: all checks passed. 1: a check failed. 77: skipped.

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TMP_ROOT="$(mktemp -d)"
trap 'rm -rf "${TMP_ROOT}"' EXIT

if ! tar --version 2>/dev/null | grep -q 'GNU tar'; then
  if ! command -v gtar > /dev/null; then
    echo "skip: GNU tar not found"
    exit 77
  fi
  mkdir -p "${TMP_ROOT}/bin"
  ln -s "$(command -v gtar)" "${TMP_ROOT}/bin/tar"
  PATH="${TMP_ROOT}/bin:${PATH}"
fi

# shellcheck source=./yb_platform_backup.sh
source "${SCRIPT_DIR}/yb_platform_backup.sh"
set +e

failures=0
check() {
  local name="$1"
  shift
  if "$@"; then
    echo "ok   ${name}"
  else
    echo "FAIL ${name}"
    failures=$((failures + 1))
  fi
}

# An archive laid out like create_backup's: the data directory tree, then the staged entries at
# the top level. The snapshot is added twice, as archives made before the staging directory had it.
make_archive() {
  local src="${TMP_ROOT}/src" snap="prometheus_snapshot/20260101T000000Z-abcdefabcdefabcd"
  rm -rf "${src}" && mkdir -p "${src}/${snap}" "${src}/yugaware/data/certs" \
    "${src}/yugaware/data/sub"
  echo cert > "${src}/yugaware/data/certs/a.crt"
  echo nested > "${src}/yugaware/data/sub/platform_dump.sql"
  echo chunk > "${src}/${snap}/chunk"
  local f
  for f in platform_dump.sql pa_ts_dump.sql pa_ts_config_only.marker yba_fips_enabled.marker \
           version_metadata_backup.json; do
    echo "${f}" > "${src}/${f}"
  done
  (cd "${src}" && tar -cf "${TMP_ROOT}/a.tar" ./yugaware && \
    tar -rf "${TMP_ROOT}/a.tar" ./platform_dump.sql ./pa_ts_dump.sql ./pa_ts_config_only.marker \
      ./yba_fips_enabled.marker ./version_metadata_backup.json ./prometheus_snapshot \
      ./prometheus_snapshot/20260101T000000Z-abcdefabcdefabcd/chunk)
  gzip -c "${TMP_ROOT}/a.tar" > "${TMP_ROOT}/a.tgz"
}

# Under set -e, as the script runs it: a failing tar inside must fail the call.
extract() {
  ( set -e; extract_restore_archive "$@" ) > /dev/null 2>&1
}

listing() {
  (cd "$1" && find . -type f | sort | tr '\n' ' ')
}

# --- extract_restore_archive ---
make_archive
dest="${TMP_ROOT}/dest" stage="${TMP_ROOT}/stage"
mkdir -p "${dest}" "${stage}"
extract "${TMP_ROOT}/a.tgz" "${dest}" "${stage}" "tar -xzf" ""
rc=$?
check "split extraction succeeds with a snapshot listed twice" test "${rc}" -eq 0
check "destination gets only the data directory tree" test "$(listing "${dest}")" = \
  "./yugaware/data/certs/a.crt ./yugaware/data/sub/platform_dump.sql "
check "staging directory gets every staged entry" test "$(listing "${stage}")" = \
  "./pa_ts_config_only.marker ./pa_ts_dump.sql ./platform_dump.sql \
./prometheus_snapshot/20260101T000000Z-abcdefabcdefabcd/chunk ./version_metadata_backup.json \
./yba_fips_enabled.marker "

rm -rf "${stage}" && mkdir -p "${stage}"
echo existing > "${dest}/yugaware/data/certs/a.crt"
extract "${TMP_ROOT}/a.tgz" "${dest}" "${stage}" "tar -xzf" "--skip-old-files"
check "--skip-old-files keeps an existing file" test "$(cat "${dest}/yugaware/data/certs/a.crt")" \
  = existing

(cd "${TMP_ROOT}/src" && tar -czf "${TMP_ROOT}/b.tgz" ./yugaware)
rm -rf "${dest}" "${stage}" && mkdir -p "${dest}" "${stage}"
extract "${TMP_ROOT}/b.tgz" "${dest}" "${stage}" "tar -xzf" ""
rc=$?
check "archive without staged entries extracts" test "${rc}" -eq 0
check "archive without staged entries leaves staging empty" test -z "$(ls -A "${stage}")"

# --- scratch_dir_for ---
K8S_SCRATCH_DIR="${TMP_ROOT}/volume"
INSIDE_K8S_POD=false
check "outside a pod the given directory is used" test "$(scratch_dir_for /x)" = /x
INSIDE_K8S_POD=true
check "in a pod without the volume the given directory is used" test "$(scratch_dir_for /x)" = /x
mkdir -p "${K8S_SCRATCH_DIR}"
check "in a pod the volume is used" test "$(scratch_dir_for /x)" = "${K8S_SCRATCH_DIR}"

# --- remove_stale_staging_dirs ---
sweep="${TMP_ROOT}/sweep"
mkdir -p "${sweep}/${BACKUP_STAGING_PREFIX}abc" "${sweep}/keep"
BACKUP_LOCK_HELD=false
remove_stale_staging_dirs "${sweep}" > /dev/null
check "without the lock staging directories are kept" test -d "${sweep}/${BACKUP_STAGING_PREFIX}abc"
BACKUP_LOCK_HELD=true
remove_stale_staging_dirs "${sweep}" > /dev/null
check "with the lock staging directories are removed" \
  test ! -e "${sweep}/${BACKUP_STAGING_PREFIX}abc"
check "with the lock other directories are kept" test -d "${sweep}/keep"

if (( failures > 0 )); then
  echo "${failures} check(s) failed"
  exit 1
fi
