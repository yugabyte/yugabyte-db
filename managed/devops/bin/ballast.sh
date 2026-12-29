#!/usr/bin/env bash
#
# Copyright (c) YugabyteDB, Inc.
#
# Creates and resizes the ballast file on the data disks of a DB node. YBA runs it as the user that
# owns the database processes.
#
#   ballast.sh disks <mount>...
#       Prints "DISK <mount> <total_bytes> <available_bytes>" for each data disk.
#
#   ballast.sh ensure <mount>=<size_bytes>...
#       Makes the ballast file on each data disk exactly that size, fully allocated. A file that
#       already is gets left alone, so a rerun only works on the disks that still need it. Prints
#       "OK <mount> created|grown|shrunk|unchanged <size_bytes>" for each disk that has it. Every
#       disk is tried; the exit code is 1 if any of them failed.

# No -e: a failure on one disk must not stop the others, and bash ignores -e in a function called
# with || anyway. Every command that can fail has to be checked.
set -uo pipefail
umask 077

readonly BALLAST_FILE="EMERGENCY_BALLAST.delete-only-per-runbook"

# Only stderr of a failed command reaches YBA on every transport.
fail() {
  echo "FAILED $1: $2" >&2
  return 1
}

# Prints "<total_bytes> <available_bytes>", from the statvfs fields the database itself uses:
# f_blocks and f_bavail, in units of f_frsize.
disk_space() {
  local blocks available block_size
  read -r blocks available block_size < <(stat -f -c '%b %a %S' "$1") || return 1
  echo "$((blocks * block_size)) $((available * block_size))"
}

file_size() {
  stat -c '%s' "$1"
}

allocated_bytes() {
  local blocks unit
  read -r blocks unit < <(stat -c '%b %B' "$1") || return 1
  echo "$((blocks * unit))"
}

print_disks() {
  local mount space
  for mount in "$@"; do
    [[ -d "$mount" ]] || { fail "$mount" "not a directory"; return 1; }
    space=$(disk_space "$mount") || { fail "$mount" "cannot read disk space"; return 1; }
    echo "DISK $mount $space"
  done
}

ensure_ballast() {
  local mount=$1 target=$2
  local file="$mount/$BALLAST_FILE"
  local size=0 allocated=0 available existed=false action=unchanged error undo undo_error

  [[ -d "$mount" ]] || { fail "$mount" "not a directory"; return 1; }
  if [[ -e "$file" || -L "$file" ]]; then
    if [[ -L "$file" || ! -f "$file" || "$(stat -c '%h' "$file")" != 1 ]]; then
      fail "$mount" "$file is not a regular file with a single link"
      return 1
    fi
    [[ -O "$file" ]] || { fail "$mount" "$file is not owned by $(id -un)"; return 1; }
    existed=true
    size=$(file_size "$file") && allocated=$(allocated_bytes "$file") \
      || { fail "$mount" "cannot read $file"; return 1; }
  fi

  if ((size > target)); then
    error=$(truncate -s "$target" "$file" 2>&1) \
      || { fail "$mount" "cannot shrink the ballast: $error"; return 1; }
    action=shrunk
    size=$target
    allocated=$(allocated_bytes "$file") || { fail "$mount" "cannot read $file"; return 1; }
  fi

  # The second condition catches a sparse file: it has the size but doesn't reserve the space.
  if ((size < target || allocated < target)); then
    read -r _ available < <(disk_space "$mount") \
      || { fail "$mount" "cannot read disk space"; return 1; }
    if ((target - allocated > available)); then
      fail "$mount" "needs $((target - allocated)) more bytes, but only $available are available"
      return 1
    fi
    if ! error=$(fallocate -l "$target" "$file" 2>&1); then
      # fallocate keeps what it allocated before failing, which could leave the disk full.
      # Truncating only frees what is past the old size, so a file that had holes before it is
      # removed instead: it wasn't a working ballast.
      if [[ "$existed" == true ]] && ((allocated >= size)); then
        undo=(truncate -s "$size" "$file")
      else
        undo=(rm -f "$file")
      fi
      undo_error=$("${undo[@]}" 2>&1) \
        || error+="; $file may still hold the space, cannot undo: $undo_error"
      fail "$mount" "cannot allocate the ballast: $error"
      return 1
    fi
    if [[ "$existed" == false ]]; then
      action=created
    elif [[ "$action" == unchanged ]]; then
      action=grown
    fi
  fi

  error=$(chmod 600 "$file" 2>&1) || { fail "$mount" "$error"; return 1; }

  size=$(file_size "$file") && allocated=$(allocated_bytes "$file") \
    || { fail "$mount" "cannot read $file"; return 1; }
  if ((size != target || allocated < target)); then
    fail "$mount" "the ballast reserves $allocated of $target bytes (file size $size)"
    return 1
  fi
  echo "OK $mount $action $target"
}

ensure_all() {
  local arg target failed=0
  for arg in "$@"; do
    target=${arg##*=}
    if [[ "$arg" != *=* || ! "$target" =~ ^[1-9][0-9]*$ ]]; then
      fail "$arg" "expected <mount>=<size_bytes>"
      return 2
    fi
  done
  for arg in "$@"; do
    ensure_ballast "${arg%=*}" "${arg##*=}" || failed=1
  done
  return "$failed"
}

command=${1:-}
shift
case "$command" in
  disks) print_disks "$@" ;;
  ensure) ensure_all "$@" ;;
  *)
    echo "Usage: ballast.sh disks <mount>... | ensure <mount>=<size_bytes>..." >&2
    exit 2
    ;;
esac
