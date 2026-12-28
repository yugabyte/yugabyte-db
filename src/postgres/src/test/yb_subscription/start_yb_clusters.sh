#!/bin/bash
# Start the two YugabyteDB clusters the harness replicates between, with the
# publisher's tables defaulting to the given replica identity.  Most settings
# here take a restart to change; wal_sender_timeout, yb_enable_cbo and the
# runtime gflags (cdcsdk_update_restart_time_interval_secs) do not, and some
# tests change them on the running cluster.
#
#   ./start_yb_clusters.sh [CHANGE|DEFAULT|FULL]   # default DEFAULT
#
# The flags are BasePgSubscriptionLifecycleTest's and BasePgSubscriptionTapTest's,
# which are the source of truth: keep this script in step with them.
set -e

PUB_RI="${1:-DEFAULT}"
case "$PUB_RI" in
  CHANGE|DEFAULT|FULL) ;;
  *) echo "usage: $0 [CHANGE|DEFAULT|FULL]" >&2; exit 1 ;;
esac

YB_SRC="${YB_SRC_ROOT:-$(cd "$(dirname "$0")/../../../../.." && pwd)}"
YUGABYTED="$YB_SRC/bin/yugabyted"
TAP_DIR="${TEST_TMPDIR:-/tmp}/yb_subscription_tap"
PUB_DIR="${PUB_BASE_DIR:-$TAP_DIR/ybpub}"
SUB_DIR="${SUB_BASE_DIR:-$TAP_DIR/ybsub}"
PUB_ADDR=127.0.0.1
SUB_ADDR=127.0.0.2
# More subscriber nodes, space separated, each joined to SUB_ADDR.  Tests that
# move the apply worker to another node (206) need at least one.
SUB_JOIN_ADDRS="${SUB_JOIN_ADDRS:-}"

# Subscriptions need transactional DDL, which comes with object locking and
# concurrent DDL (the flag validators tie them together on masters and tservers
# alike), and advisory locks, which the apply worker takes to exclude workers on
# other nodes.  ysql_yb_publish_ddl_queue lets a slot stream
# yb_xcluster_ddl_replication.ddl_queue, for the DDL replication tests.
master_flags="master_auto_run_initdb=true,\
TEST_dcheck_for_missing_schema_packing=false,\
ysql_yb_enable_pg_subscription=true,\
ysql_yb_enable_advisory_locks=true,\
ysql_yb_ddl_transaction_block_enabled=true,\
enable_object_locking_for_table_locks=true,\
ysql_yb_publish_ddl_queue=true"

# The replica identity is the gflag, not only the GUC: the master builds a
# stream's replica identities from the DocDB schema, which follows the gflag,
# while pg_class follows the GUC.  A HYBRID_TIME slot's restart time, which
# wait_for_catchup polls, moves once per cdcsdk_update_restart_time_interval_secs.
tserver_flags="ysql_yb_enable_pg_subscription=true,\
TEST_dcheck_for_missing_schema_packing=false,\
ysql_yb_enable_advisory_locks=true,\
ysql_yb_ddl_transaction_block_enabled=true,\
enable_object_locking_for_table_locks=true,\
ysql_yb_publish_ddl_queue=true,\
allowed_preview_flags_csv=ysql_yb_enable_replication_slot_exclusive_lock,\
ysql_yb_enable_replication_slot_exclusive_lock=true,\
ysql_cdc_active_replication_slot_window_ms=0,\
cdcsdk_update_restart_time_interval_secs=1,\
cdc_send_null_before_image_if_not_exists=true,\
cdc_enable_intra_transactional_before_image=true,\
ysql_enable_auto_analyze=false,\
ysql_num_shards_per_tserver=1"

pg_conf="yb_subscription_takeover_probe_interval_ms=10000,\
max_logical_replication_workers=6,wal_sender_timeout=6s,yb_enable_cbo=on"

start_one()
{
	local base_dir=$1 addr=$2 ri=$3 join=$4
	"$YUGABYTED" start \
		--base_dir="$base_dir" \
		--advertise_address="$addr" \
		${join:+--join="$join"} \
		--master_flags "$master_flags" \
		--tserver_flags "$tserver_flags,ysql_yb_default_replica_identity=$ri,\
ysql_pg_conf_csv={$pg_conf,yb_default_replica_identity=$ri}"
}

# "yugabyted stop" cannot be trusted here: it dies with
#   TypeError: wait_until_stop() missing 1 required positional argument: 'pid'
# and returns having killed nothing, or having killed asynchronously.  Either
# way the next start loses the port race against the processes still shutting
# down and reports "default port(s) 5433 already in use", leaving one cluster
# up and one down.  So ask politely, then wait for the port to actually free,
# then insist.
# lsof, unlike ss, exists on macOS as well as Linux.
listening()
{
	lsof -nP -iTCP@"$1":5433 -sTCP:LISTEN >/dev/null 2>&1
}

stop_one()
{
	local base_dir=$1 addr=$2 i

	"$YUGABYTED" stop --base_dir="$base_dir" >/dev/null 2>&1 || true

	for i in $(seq 1 30); do
		listening "$addr" || return 0
		sleep 1
	done

	# Still listening after 30s: kill what belongs to this base_dir only.
	echo "  $addr:5433 still held after yugabyted stop; killing $base_dir processes"
	pkill -f "fs_data_dirs=$base_dir/data" 2>/dev/null || true
	for i in $(seq 1 30); do
		listening "$addr" || return 0
		sleep 1
	done
	echo "ERROR: $addr:5433 is still in use; not starting on top of it" >&2
	exit 1
}

echo "Stopping any running clusters..."
stop_one "$PUB_DIR" "$PUB_ADDR"
stop_one "$SUB_DIR" "$SUB_ADDR"
for addr in $SUB_JOIN_ADDRS; do
	stop_one "$SUB_DIR-$addr" "$addr"
done

echo "Starting publisher ($PUB_ADDR), replica identity $PUB_RI..."
start_one "$PUB_DIR" "$PUB_ADDR" "$PUB_RI"

# The subscriber's own tables' replica identity does not affect apply, so it is
# held at DEFAULT to keep the publisher the only variable.
echo "Starting subscriber ($SUB_ADDR)..."
start_one "$SUB_DIR" "$SUB_ADDR" DEFAULT
for addr in $SUB_JOIN_ADDRS; do
	echo "Starting subscriber node $addr, joined to $SUB_ADDR..."
	start_one "$SUB_DIR-$addr" "$addr" DEFAULT "$SUB_ADDR"
done

echo
YSQLSH="$YB_SRC/build/latest/postgres/bin/ysqlsh"

# yugabyted returns while YSQL is still "Not Ready", so verifying straight away
# reports a connection refused that means nothing.  Wait for both to answer.
wait_ready()
{
	local addr=$1 i
	for i in $(seq 1 60); do
		if "$YSQLSH" "host=$addr port=5433 user=yugabyte dbname=yugabyte" \
			-t -A -c "SELECT 1" >/dev/null 2>&1; then
			return 0
		fi
		sleep 5
	done
	echo "ERROR: $addr:5433 never accepted connections" >&2
	exit 1
}

echo "Waiting for YSQL on both clusters..."
wait_ready "$PUB_ADDR"
for addr in $SUB_ADDR $SUB_JOIN_ADDRS; do
	wait_ready "$addr"
done

echo "Verifying the settings actually took effect:"
"$YSQLSH" "host=$PUB_ADDR port=5433 user=yugabyte dbname=postgres" -t -A \
	-c "SELECT 'publisher yb_default_replica_identity=' || current_setting('yb_default_replica_identity')"
"$YSQLSH" "host=$SUB_ADDR port=5433 user=yugabyte dbname=postgres" -t -A \
	-c "SELECT 'subscriber yb_enable_pg_subscription=' || current_setting('yb_enable_pg_subscription')"
echo "Done."
