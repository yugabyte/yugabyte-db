#!/bin/bash
# Start or stop the clusters apply_bench.py drains between: a three-node (RF3)
# YugabyteDB subscriber, a one-node YugabyteDB publisher and a PostgreSQL
# publisher.  Addresses and ports are chosen not to collide with the TAP
# harness clusters on 127.0.0.1 and 127.0.0.2.
#
#   ./clusters.sh start [sub|ybpub|pgpub ...]   # default: all three
#   ./clusters.sh stop  [sub|ybpub|pgpub ...]
#   ./clusters.sh destroy                       # stop and delete the data
#
# SUB_SRC and PUB_SRC name the source trees whose build/latest runs the
# subscriber and the YugabyteDB publisher.  Keep PUB_SRC on one build while
# SUB_SRC changes, so the subscriber is the only variable between runs.
set -e

# The daemons take their log directory from TEST_TMPDIR when it is set.
unset TEST_TMPDIR

HERE="$(cd "$(dirname "$0")" && pwd)"
SUB_SRC="${SUB_SRC:-$(cd "$HERE/../../../../../.." && pwd)}"
PUB_SRC="${PUB_SRC:-$SUB_SRC}"
BASE="${BENCH_BASE_DIR:-/tmp/yb-apply-bench}"
PG_BIN="${PG_BIN:-}"
PG_PORT="${PG_PORT:-5440}"

YBPUB_ADDR=127.0.0.11
SUB_ADDRS=(127.0.0.12 127.0.0.13 127.0.0.14)

# Extra subscriber GUCs, comma-separated, for example
# SUB_EXTRA_PG_CONF=yb_subscription_apply_batch_max_txns=1
SUB_EXTRA_PG_CONF="${SUB_EXTRA_PG_CONF:-}"

pg_conf="yb_enable_pg_subscription=on,max_logical_replication_workers=8,\
yb_enable_replication_slot_exclusive_lock=on,yb_default_replica_identity=DEFAULT"

# The same flag set as ../start_yb_clusters.sh in pgoutput mode, less the
# debug-build workarounds; see ../README for why each one is needed.
start_node()
{
	local src=$1 dir=$2 addr=$3 join=$4 extra_conf=$5
	"$src/bin/yugabyted" start \
		--base_dir="$dir" \
		--advertise_address="$addr" \
		${join:+--join="$join"} \
		--ui=false \
		--callhome=false \
		--master_flags "ysql_yb_enable_pg_subscription=true" \
		--tserver_flags "ysql_yb_enable_replication_commands=true,\
ysql_yb_enable_pg_subscription=true,\
ysql_yb_use_commit_time_ht_in_replication=true,\
ysql_yb_default_replica_identity=DEFAULT,\
cdc_enable_intra_transactional_before_image=true,\
ysql_pg_conf_csv={$pg_conf${extra_conf:+,$extra_conf}}"
}

# "yugabyted stop" can return before the processes are gone; wait for the port.
stop_node()
{
	local src=$1 dir=$2 addr=$3 i
	[ -d "$dir" ] || return 0
	"$src/bin/yugabyted" stop --base_dir="$dir" >/dev/null 2>&1 || true
	for i in $(seq 1 30); do
		ss -ltn 2>/dev/null | grep -q "$addr:5433" || return 0
		sleep 1
	done
	pkill -f "fs_data_dirs=$dir/data" 2>/dev/null || true
	sleep 5
}

wait_ysql()
{
	local src=$1 addr=$2 i
	for i in $(seq 1 60); do
		"$src/build/latest/postgres/bin/ysqlsh" \
			"host=$addr port=5433 user=yugabyte dbname=yugabyte" \
			-t -A -c "SELECT 1" >/dev/null 2>&1 && return 0
		sleep 5
	done
	echo "ERROR: $addr:5433 never accepted connections" >&2
	exit 1
}

create_db()
{
	local src=$1 addr=$2
	"$src/build/latest/postgres/bin/ysqlsh" \
		"host=$addr port=5433 user=yugabyte dbname=yugabyte" -t -A \
		-c "SELECT 1 FROM pg_database WHERE datname = 'bench'" | grep -q 1 ||
	"$src/build/latest/postgres/bin/ysqlsh" \
		"host=$addr port=5433 user=yugabyte dbname=yugabyte" -c "CREATE DATABASE bench"
}

start_sub()
{
	local i fresh=true
	[ -d "$BASE/sub1" ] && fresh=false

	# A new cluster needs each node up before the next joins it.  A restarted
	# one has no quorum, and so no YSQL, until two nodes are back.
	start_node "$SUB_SRC" "$BASE/sub1" "${SUB_ADDRS[0]}" "" "$SUB_EXTRA_PG_CONF"
	if $fresh; then wait_ysql "$SUB_SRC" "${SUB_ADDRS[0]}"; fi
	for i in 1 2; do
		start_node "$SUB_SRC" "$BASE/sub$((i + 1))" "${SUB_ADDRS[$i]}" \
			"${SUB_ADDRS[0]}" "$SUB_EXTRA_PG_CONF"
		if $fresh; then wait_ysql "$SUB_SRC" "${SUB_ADDRS[$i]}"; fi
	done
	for i in 0 1 2; do
		wait_ysql "$SUB_SRC" "${SUB_ADDRS[$i]}"
	done
	create_db "$SUB_SRC" "${SUB_ADDRS[0]}"
}

stop_sub()
{
	local i
	for i in 2 1 0; do
		stop_node "$SUB_SRC" "$BASE/sub$((i + 1))" "${SUB_ADDRS[$i]}"
	done
}

start_ybpub()
{
	start_node "$PUB_SRC" "$BASE/ybpub" "$YBPUB_ADDR" "" ""
	wait_ysql "$PUB_SRC" "$YBPUB_ADDR"
	create_db "$PUB_SRC" "$YBPUB_ADDR"
}

stop_ybpub()
{
	stop_node "$PUB_SRC" "$BASE/ybpub" "$YBPUB_ADDR"
}

need_pg_bin()
{
	if [ -z "$PG_BIN" ] || [ ! -x "$PG_BIN/pg_ctl" ]; then
		echo "ERROR: set PG_BIN to a PostgreSQL bin directory" >&2
		exit 1
	fi
}

start_pgpub()
{
	need_pg_bin
	local data="$BASE/pgpub"
	if [ ! -d "$data" ]; then
		"$PG_BIN/initdb" -D "$data" -U postgres >/dev/null
		cat >>"$data/postgresql.conf" <<EOF
port = $PG_PORT
listen_addresses = '127.0.0.1'
wal_level = logical
max_wal_senders = 20
max_replication_slots = 20
shared_buffers = 1GB
max_wal_size = 8GB
synchronous_commit = off
EOF
	fi
	"$PG_BIN/pg_ctl" -D "$data" -l "$data/logfile" -w start
	"$PG_BIN/psql" -h 127.0.0.1 -p "$PG_PORT" -U postgres -d postgres -t -A \
		-c "SELECT 1 FROM pg_database WHERE datname = 'bench'" | grep -q 1 ||
	"$PG_BIN/psql" -h 127.0.0.1 -p "$PG_PORT" -U postgres -d postgres \
		-c "CREATE DATABASE bench"
}

stop_pgpub()
{
	need_pg_bin
	[ -d "$BASE/pgpub" ] || return 0
	"$PG_BIN/pg_ctl" -D "$BASE/pgpub" -m fast -w stop >/dev/null 2>&1 || true
}

cmd="${1:-}"
[ $# -gt 0 ] && shift
targets=("$@")
[ ${#targets[@]} -eq 0 ] && targets=(ybpub pgpub sub)

case "$cmd" in
  start)
	mkdir -p "$BASE"
	for t in "${targets[@]}"; do
		echo "Starting $t..."
		"start_$t"
	done
	;;
  stop)
	for t in "${targets[@]}"; do
		echo "Stopping $t..."
		"stop_$t"
	done
	;;
  destroy)
	stop_sub
	stop_ybpub
	[ -n "$PG_BIN" ] && stop_pgpub
	rm -rf "$BASE/sub1" "$BASE/sub2" "$BASE/sub3" "$BASE/ybpub" "$BASE/pgpub"
	;;
  *)
	echo "usage: $0 start|stop [sub|ybpub|pgpub ...] | destroy" >&2
	exit 1
	;;
esac
