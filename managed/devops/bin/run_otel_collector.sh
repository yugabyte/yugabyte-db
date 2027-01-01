#!/usr/bin/env bash
#
# Copyright (c) YugabyteDB, Inc.
#
# Runs the OpenTelemetry collector that sits next to YugabyteDB Anywhere: the yba-installer
# service and the yugaware chart's otel-collector container both start it.
#
# YBA owns everything in --config-dir: it writes config.yml, the file_sd target files and the
# secrets the config refers to. This script only runs the collector:
#   - it unpacks the otelcol-unified build YBA ships for DB nodes from --package-dir, or runs the
#     collector binary given with --binary instead (YBA ships Linux builds only, so a laptop needs
#     one of its own; see "Running the OpenTelemetry collector next to YBA locally" in
#     managed/README.md);
#   - it starts the collector once config.yml exists, and stops it while there is none, since a
#     collector without pipelines refuses to start;
#   - it sends the collector SIGHUP when config.yml changes, which makes it reload the file;
#   - it gives the collector the variables in secrets/collector.env, and restarts it when they
#     change;
#   - it restarts the collector when it exits.
# Target files and key files need nothing from here: the collector watches those itself.

set -euo pipefail

CONFIG_DIR=""
PACKAGE_DIR=""
WORK_DIR=""
BINARY=""
POLL_SECONDS=10

usage() {
  echo "usage: $0 --config-dir <dir> (--package-dir <dir> --work-dir <dir> | --binary <file>)" \
    "[--poll-seconds <n>]" >&2
  exit 2
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --config-dir) CONFIG_DIR="$2"; shift 2 ;;
    --package-dir) PACKAGE_DIR="$2"; shift 2 ;;
    --work-dir) WORK_DIR="$2"; shift 2 ;;
    --binary) BINARY="$2"; shift 2 ;;
    --poll-seconds) POLL_SECONDS="$2"; shift 2 ;;
    *) usage ;;
  esac
done
[[ -n "$CONFIG_DIR" ]] || usage
[[ -n "$BINARY" || ( -n "$PACKAGE_DIR" && -n "$WORK_DIR" ) ]] || usage

CONFIG_FILE="$CONFIG_DIR/config.yml"
ENV_FILE="$CONFIG_DIR/secrets/collector.env"

log() {
  echo "$(date -u +%Y-%m-%dT%H:%M:%SZ) run_otel_collector: $*" >&2
}

if [[ -n "$BINARY" ]]; then
  if [[ ! -x "$BINARY" ]]; then
    log "$BINARY is not an executable file"
    exit 1
  fi
else
  case "$(uname -m)" in
    x86_64|amd64) ARCH=amd64 ;;
    aarch64|arm64) ARCH=arm64 ;;
    *) log "unsupported architecture $(uname -m)"; exit 1 ;;
  esac

  # The newest otelcol-unified archive for this architecture. YBA ships one per architecture.
  PACKAGE=$(find "$PACKAGE_DIR" -maxdepth 1 -name "otelcol-unified_*_linux_${ARCH}.tar.gz" \
    | sort -V | tail -n 1)
  if [[ -z "$PACKAGE" ]]; then
    log "no otelcol-unified archive for linux/${ARCH} in $PACKAGE_DIR"
    exit 1
  fi

  # Unpack each archive into its own directory once, so an upgrade switches binaries cleanly.
  BIN_DIR="$WORK_DIR/$(basename "$PACKAGE" .tar.gz)"
  BINARY="$BIN_DIR/otelcol-unified"
  if [[ ! -x "$BINARY" ]]; then
    log "unpacking $PACKAGE"
    mkdir -p "$BIN_DIR"
    tar --no-same-owner -xzf "$PACKAGE" -C "$BIN_DIR" otelcol-unified
  fi
fi

mkdir -p "$CONFIG_DIR"

COLLECTOR_PID=""
CONFIG_SUM=""
ENV_SUM=""

config_sum() {
  cksum < "$CONFIG_FILE" 2>/dev/null || true
}

env_sum() {
  { cat "$ENV_FILE" 2>/dev/null || true; } | cksum
}

running() {
  [[ -n "$COLLECTOR_PID" ]] && kill -0 "$COLLECTOR_PID" 2>/dev/null
}

start_collector() {
  CONFIG_SUM=$(config_sum)
  ENV_SUM=$(env_sum)
  (
    if [[ -f "$ENV_FILE" ]]; then
      set -a
      # shellcheck source=/dev/null
      . "$ENV_FILE"
    fi
    exec "$BINARY" --config "$CONFIG_FILE"
  ) &
  COLLECTOR_PID=$!
  log "started collector (pid $COLLECTOR_PID)"
}

stop_collector() {
  if running; then
    log "stopping collector (pid $COLLECTOR_PID)"
    kill -TERM "$COLLECTOR_PID" 2>/dev/null || true
    wait "$COLLECTOR_PID" 2>/dev/null || true
  fi
  COLLECTOR_PID=""
}

trap 'stop_collector; exit 0' TERM INT

while true; do
  if [[ ! -f "$CONFIG_FILE" ]]; then
    stop_collector
  elif ! running; then
    if [[ -n "$COLLECTOR_PID" ]]; then
      wait "$COLLECTOR_PID" 2>/dev/null || true
      log "collector exited; restarting"
      COLLECTOR_PID=""
    fi
    start_collector
  elif [[ "$(env_sum)" != "$ENV_SUM" ]]; then
    log "credentials changed; restarting collector"
    stop_collector
    start_collector
  else
    sum=$(config_sum)
    if [[ "$sum" != "$CONFIG_SUM" ]]; then
      log "config changed; reloading collector"
      CONFIG_SUM="$sum"
      kill -HUP "$COLLECTOR_PID" 2>/dev/null || true
    fi
  fi
  # Sleeping in the background keeps the TERM trap responsive.
  sleep "$POLL_SECONDS" &
  wait $! 2>/dev/null || true
done
