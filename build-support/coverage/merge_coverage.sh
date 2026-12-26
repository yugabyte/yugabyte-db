#!/usr/bin/env bash
# Merges .profraw files written by a cov build and produces per-object coverage reports.
#
# Usage: merge_coverage.sh <build_root> <output_dir> <profraw_dir>...
#
# Raw profiles are grouped by the build ID recorded in them and merged once per instrumented object
# (each shared library and executable). Merging all of them into one profile would mix
# same-named functions of different objects (e.g. PostgreSQL code built for both frontend and
# backend), and llvm-cov drops the counters of such functions.
#
# Writes to <output_dir>:
#   profdata/<name>.profdata  merged profile of each object
#   report/<name>.txt         per-file llvm-cov report of each object
#   summary.txt               llvm-cov report TOTAL line of each object
#   coverage.lcov             LCOV records of all objects

set -euo pipefail

if [[ $# -lt 3 ]]; then
  echo "Usage: ${0##*/} <build_root> <output_dir> <profraw_dir>..." >&2
  exit 1
fi

build_root=$(cd "$1" && pwd)
output_dir=$2
shift 2

llvm_bin="$(cat "$build_root/llvm_path.txt")/bin"
jobs=$(nproc 2>/dev/null || echo 4)
ids_dir=$output_dir/profraw_by_build_id
rm -rf "$ids_dir"
mkdir -p "$output_dir/report" "$output_dir/profdata" "$ids_dir"

profraw_count=0
while IFS= read -r -d '' profraw; do
  profraw_count=$((profraw_count + 1))
  in_ids=false
  has_id=false
  while IFS= read -r line; do
    if [[ $line == "Binary IDs:"* ]]; then
      in_ids=true
    elif $in_ids && [[ $line =~ ^[[:space:]]*([0-9a-f]+)[[:space:]]*$ ]]; then
      echo "$profraw" >> "$ids_dir/${BASH_REMATCH[1]}"
      has_id=true
    fi
  done < <("$llvm_bin/llvm-profdata" show --binary-ids "$profraw" 2>/dev/null || true)
  $has_id || echo "Skipped $profraw: unreadable or without a build ID" >&2
done < <(find -H "$@" -name '*.profraw' -type f -print0)

if [[ $profraw_count -eq 0 ]]; then
  echo "No .profraw files found in: $*" >&2
  exit 1
fi
echo "Found $profraw_count raw profiles"

: > "$output_dir/coverage.lcov"
: > "$output_dir/summary.txt"
for object in "$build_root"/lib/*.so "$build_root"/bin/* "$build_root"/postgres/lib/*.so \
              "$build_root"/postgres/bin/*; do
  [[ -f $object && $(head -c 4 "$object") == $'\x7fELF' ]] || continue
  sections=$("$llvm_bin/llvm-objdump" -h "$object")
  [[ $sections == *__llvm_prf_cnts* ]] || continue
  name=${object##*/}
  notes=$("$llvm_bin/llvm-readelf" -n "$object")
  if [[ ! $notes =~ Build\ ID:\ ([0-9a-f]+) ]]; then
    echo "Skipped $name: no build ID" >&2
    continue
  fi
  build_id=${BASH_REMATCH[1]}
  if [[ ! -s $ids_dir/$build_id ]]; then
    echo "Skipped $name: no raw profiles" >&2
    continue
  fi
  profdata=$output_dir/profdata/$name.profdata
  "$llvm_bin/llvm-profdata" merge -sparse --failure-mode=all -j "$jobs" \
    --input-files="$ids_dir/$build_id" -o "$profdata"
  report=$output_dir/report/$name.txt
  if ! "$llvm_bin/llvm-cov" report "$object" -instr-profile="$profdata" \
       > "$report" 2> "$report.err" || ! grep -q '^TOTAL' "$report"; then
    echo "Skipped $name: llvm-cov report failed: $(head -c 200 "$report.err")" >&2
    rm -f "$report" "$report.err"
    continue
  fi
  rm -f "$report.err"
  echo "$name $(grep '^TOTAL' "$report")" >> "$output_dir/summary.txt"
  if ! "$llvm_bin/llvm-cov" export "$object" -format=lcov -instr-profile="$profdata" \
       >> "$output_dir/coverage.lcov"; then
    echo "Skipped $name in coverage.lcov: llvm-cov export failed" >&2
  fi
done

echo "Reports: $output_dir/summary.txt, $output_dir/report/, $output_dir/coverage.lcov"
