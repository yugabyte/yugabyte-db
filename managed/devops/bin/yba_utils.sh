#!/bin/bash
#
# Copyright 2026 YugabyteDB, Inc. and Contributors
#
# Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
# may not use this file except in compliance with the License. You
# may obtain a copy of the License at
#
# https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt

create_bundle_tar_as_current_user() {
  local_tar_path=$1
  staging_dir=$2

  mkdir -p "$(dirname "$local_tar_path")"
  tar --warning=no-file-changed -czf "$local_tar_path" -C "$staging_dir" .
}

_byte_size_for_path() {
  local path=$1
  local size=0
  if [ -f "$path" ] || [ -L "$path" ]
  then
    size=$(stat -c%s "$path" 2>/dev/null || stat -f%z "$path" 2>/dev/null || echo 0)
  elif [ -d "$path" ]
  then
    size=$(du -sb "$path" 2>/dev/null | awk '{print $1}')
    size=${size:-0}
  fi
  printf '%s' "$size"
}

_emit_estimate_result() {
  local total=${1:-0}
  if ! [[ "$total" =~ ^[0-9]+$ ]]
  then
    total=0
  fi
  if [ "$total" -le 0 ]
  then
    echo "ESTIMATE_STATUS=EMPTY"
    echo "ESTIMATE_SIZE=0"
  else
    echo "ESTIMATE_STATUS=OK"
    echo "ESTIMATE_SIZE=$total"
  fi
}

estimate_application_logs_size() {
  SUPPORT_BUNDLE_ESTIMATE_ONLY=1 create_application_logs_bundle "$@"
}

# Collect YBA application logs on the platform host (v1 ApplicationLogsComponent parity).
create_application_logs_bundle() {
  log_dir=""
  start_date=""
  end_date=""
  local_tar_path=""
  application_logs_regex=""
  application_logs_sdf=""
  live_log_name=""

  while [ "$#" -gt 0 ]
  do
    case "$1" in
      --log_dir)
        log_dir=$2
        shift 2
        ;;
      --start_date)
        start_date=$2
        shift 2
        ;;
      --end_date)
        end_date=$2
        shift 2
        ;;
      --remote_tar_path|--local_tar_path)
        local_tar_path=$2
        shift 2
        ;;
      --application_logs_regex)
        application_logs_regex=$2
        shift 2
        ;;
      --application_logs_sdf)
        application_logs_sdf=$2
        shift 2
        ;;
      --live_log_name)
        live_log_name=$2
        shift 2
        ;;
      *)
        echo "Unknown argument: $1"
        echo "BUNDLE_STATUS=FAILED"
        exit 1
        ;;
    esac
  done

  if [ -z "$log_dir" ] || [ -z "$start_date" ] || [ -z "$end_date" ] || [ -z "$local_tar_path" ]
  then
    echo "Missing required args for create_application_logs_bundle"
    echo "BUNDLE_STATUS=FAILED"
    exit 1
  fi

  if [ -z "$application_logs_regex" ]
  then
    application_logs_regex='application-log-[0-9]{4}-[0-9]{2}-[0-9]{2}(\.[0-9]+)?(\.gz)?'
  fi
  if [ -z "$application_logs_sdf" ]
  then
    application_logs_sdf="'application-log-'yyyy-MM-dd"
  fi
  if [ -z "$live_log_name" ]
  then
    live_log_name="application.log"
  fi

  if [ ! -d "$log_dir" ]
  then
    echo "Log directory does not exist: $log_dir"
    echo "BUNDLE_STATUS=EMPTY"
    exit 0
  fi

  python_bin="python3"
  if ! command -v "$python_bin" >/dev/null 2>&1
  then
    python_bin="python"
  fi
  if ! command -v "$python_bin" >/dev/null 2>&1
  then
    echo "Python is required to filter application logs by date"
    echo "BUNDLE_STATUS=FAILED"
    exit 1
  fi

  tmp_root="$(mktemp -d)"
  cleanup_cmd() {
    rm -rf "$tmp_root"
  }
  # Runs on YBA's SIGTERM at abort. A timeout is a SIGKILL, so YBA also points TMPDIR at a
  # directory it deletes itself.
  trap cleanup_cmd EXIT
  staging_dir="$tmp_root/staging/application_logs"
  mkdir -p "$staging_dir"
  file_list_path="$tmp_root/files.txt"

  if ! "$python_bin" - "$log_dir" "$start_date" "$end_date" \
      "$application_logs_regex" "$application_logs_sdf" "$file_list_path" "$live_log_name" <<'PY'
import datetime as dt
import re
import sys
from pathlib import Path

log_dir = Path(sys.argv[1])
start_raw = sys.argv[2].strip()
end_raw = sys.argv[3].strip()
regex_pattern = sys.argv[4]
sdf_pattern = sys.argv[5]
output_path = Path(sys.argv[6])
live_log_name = sys.argv[7]

def parse_bound(raw: str) -> dt.datetime:
    raw = raw.strip()
    layouts = (
        "%Y-%m-%dT%H:%M:%SZ",
        "%Y-%m-%dT%H:%M:%S",
        "%Y-%m-%d %H:%M:%S",
        "%Y-%m-%d",
    )
    for layout in layouts:
        try:
            return dt.datetime.strptime(raw, layout)
        except ValueError:
            continue
    raise ValueError(f"invalid date {raw!r}")

def parse_end_bound(raw: str) -> dt.datetime:
    parsed = parse_bound(raw)
    if re.fullmatch(r"\d{4}-\d{2}-\d{2}", raw.strip()):
        return parsed.replace(hour=23, minute=59, second=59, microsecond=999999)
    return parsed

def truncate_to_day(value: dt.datetime) -> dt.datetime:
    return value.replace(hour=0, minute=0, second=0, microsecond=0)

def to_host_local(value: dt.datetime, raw: str) -> dt.datetime:
    # A trailing Z marks a UTC instant; file names carry host-local dates, as v1 reads them.
    if raw.strip().endswith("Z"):
        return value.replace(tzinfo=dt.timezone.utc).astimezone().replace(tzinfo=None)
    return value

def java_simple_date_format_to_strptime(pattern: str) -> str:
    # Minimal mapping for application log SDF patterns used by YBA.
    mapping = {
        "yyyy": "%Y",
        "MM": "%m",
        "dd": "%d",
        "HH": "%H",
        "mm": "%M",
        "ss": "%S",
    }
    result = []
    i = 0
    while i < len(pattern):
        if pattern[i] == "'":
            # Quoted text, such as a log file name prefix, where '' stands for a quote.
            literal = []
            i += 1
            while True:
                end = pattern.find("'", i)
                if end == -1:
                    raise ValueError(f"invalid sdf pattern {pattern!r}")
                literal.append(pattern[i:end])
                i = end + 1
                if not pattern.startswith("'", i):
                    break
                literal.append("'")
                i += 1
            # An empty pair outside quotes is a quote too.
            result.append("".join(literal).replace("%", "%%") or "'")
            continue
        matched = False
        for token in ("yyyy", "MM", "dd", "HH", "mm", "ss"):
            if pattern.startswith(token, i):
                result.append(mapping[token])
                i += len(token)
                matched = True
                break
        if not matched:
            result.append(pattern[i].replace("%", "%%"))
            i += 1
    return "".join(result)

# Selection matches v1's ApplicationLogsComponent; every value below is in the host's local time.
start_date = truncate_to_day(to_host_local(parse_bound(start_raw), start_raw))
end_date = to_host_local(parse_end_bound(end_raw), end_raw)
today = truncate_to_day(dt.datetime.now())

def is_between(check: dt.datetime, start: dt.datetime, end: dt.datetime) -> bool:
    return start <= check <= end

selected = []
# The live log holds everything since the last rollover, so it belongs whenever the window
# reaches today.
if (log_dir / live_log_name).is_file() and end_date >= today:
    selected.append(log_dir / live_log_name)

compiled = re.compile(regex_pattern)
strptime_pattern = java_simple_date_format_to_strptime(sdf_pattern)
rollover_index = re.compile(r"\.(\d+)(\.gz)?$")

def parse_file_date(name: str):
    stem = name[:-3] if name.endswith(".gz") else name
    # Archives carry logback's %i rollover index (application-log-2026-08-20.0.gz).
    for candidate in (stem, re.sub(r"\.\d+$", "", stem)):
        try:
            return dt.datetime.strptime(candidate, strptime_pattern)
        except ValueError:
            continue
    return None

rolled = []
for entry in log_dir.iterdir():
    name = entry.name
    if not entry.is_file() or name == live_log_name or not compiled.fullmatch(name):
        continue
    file_date = parse_file_date(name)
    if file_date is None:
        continue
    index = rollover_index.search(name)
    rolled.append((file_date, int(index.group(1)) if index else -1, entry))

# Newest first: every archive dated in the window, then the newest archive before it as a margin
# against skew between the requested dates and the dates in the file names.
rolled.sort(key=lambda item: (item[0], item[1]), reverse=True)
for file_date, _, entry in rolled:
    if is_between(file_date, start_date, end_date):
        selected.append(entry)
    elif file_date < start_date:
        selected.append(entry)
        break

with output_path.open("w", encoding="utf-8") as handle:
    for path in selected:
        handle.write(f"{path}\n")
PY
  then
    rm -rf "$tmp_root"
    echo "Failed to filter application logs"
    echo "BUNDLE_STATUS=FAILED"
    exit 1
  fi

  if [ ! -s "$file_list_path" ]
  then
    rm -rf "$tmp_root"
    echo "No application logs matched the requested date range."
    echo "BUNDLE_STATUS=EMPTY"
    exit 0
  fi

  if [ "${SUPPORT_BUNDLE_ESTIMATE_ONLY:-}" = "1" ]
  then
    total=0
    while IFS= read -r source_file
    do
      if [ -n "$source_file" ] && [ -f "$source_file" ]
      then
        total=$((total + $(_byte_size_for_path "$source_file")))
      fi
    done < "$file_list_path"
    rm -rf "$tmp_root"
    _emit_estimate_result "$total"
    exit 0
  fi

  while IFS= read -r source_file
  do
    if [ -z "$source_file" ] || [ ! -f "$source_file" ]
    then
      continue
    fi
    dest_file="$staging_dir/$(basename "$source_file")"
    if ! err=$(cp -Lp "$source_file" "$dest_file" 2>&1)
    then
      rm -f -- "$dest_file"
      echo "COPY_FAILURE=${source_file}: ${err//$'\n'/; }"
    fi
  done < "$file_list_path"

  if [ -z "$(find "$staging_dir" -type f -print -quit)" ]
  then
    rm -rf "$tmp_root"
    echo "No application logs copied into bundle staging directory."
    echo "BUNDLE_STATUS=EMPTY"
    exit 0
  fi

  if ! create_bundle_tar_as_current_user "$local_tar_path" "$tmp_root/staging"
  then
    rm -rf "$tmp_root"
    rm -f "$local_tar_path"
    echo "Failed to create application logs bundle tar at $local_tar_path"
    echo "BUNDLE_STATUS=FAILED"
    exit 1
  fi
  rm -rf "$tmp_root"
  echo "BUNDLE_STATUS=OK"
  echo "BUNDLE_PATH=$local_tar_path"
  echo "Created application logs bundle at $local_tar_path"
}

# Dispatch only to a function defined above. YBA pins params[0] to the manifest entrypoint; this
# keeps any other first argument from being run as a command.
if [ "$#" -gt 0 ]; then
  if ! declare -F -- "$1" >/dev/null; then
    echo "Unknown function: $1" >&2
    exit 2
  fi
  "$@"
fi
