#!/bin/bash
# Start the two YugabyteDB clusters the harness replicates between, in one of the
# two configurations the suite is characterised under.  Both need a restart to
# change, since every setting here is either a gflag or PGC_POSTMASTER.
#
#   ./start_yb_clusters.sh pgoutput   # publisher tables default to DEFAULT
#   ./start_yb_clusters.sh yboutput   # publisher defaults to CHANGE, subscriber
#                                     # creates its slots with yboutput
#
# pgoutput is the configuration a PostgreSQL subscriber could also reach.
# yboutput is YugabyteDB's own default replica identity end to end, and needs
# the yb_subscription_use_yboutput build.  See the README for why each flag is
# here; every one of them fails as a hang rather than an error.
set -e

MODE="${1:-pgoutput}"
case "$MODE" in
  pgoutput|yboutput) ;;
  *) echo "usage: $0 [pgoutput|yboutput]" >&2; exit 1 ;;
esac

YB_SRC="${YB_SRC_ROOT:-$(cd "$(dirname "$0")/../../../../.." && pwd)}"
YUGABYTED="$YB_SRC/bin/yugabyted"
PUB_DIR="${PUB_BASE_DIR:-/tmp/yb_subscription_tap/ybpub}"
SUB_DIR="${SUB_BASE_DIR:-/tmp/yb_subscription_tap/ybsub}"
PUB_ADDR="${PUB_ADDR:-127.0.0.1}"
SUB_ADDR="${SUB_ADDR:-127.0.0.2}"
# More subscriber nodes, space separated, each joined to SUB_ADDR.  The apply
# worker can run on any node, so tests that move it need at least one.
SUB_JOIN_ADDRS="${SUB_JOIN_ADDRS:-}"

# The publisher's replica identity is the variable under test.  It must be the
# gflag, not only the GUC: the master builds the stream's replica-identity map
# from the DocDB schema, which comes from the gflag, while pg_class comes from
# the GUC.  Setting only the GUC leaves pg_class disagreeing with the stream.
if [ "$MODE" = yboutput ]; then
  PUB_RI=CHANGE
  SUB_EXTRA=",yb_subscription_use_yboutput=on"
else
  PUB_RI=DEFAULT
  SUB_EXTRA=""
fi

# cdc_enable_intra_transactional_before_image lets a publisher build the before
# image of a row its own uncommitted transaction wrote; without it 015_stream and
# 016_stream_subxact never get past "Failed to get the beforeimage".
#
# DDL inside a transaction block is on by default in release builds and off in
# debug ones.  Turn it on so a debug build runs the mode that ships: with it off,
# 017_stream_ddl and 019_stream_subxact_ddl_abort abort on the publisher before
# anything is replicated.  It comes with object locking for table locks and
# concurrent DDL, which the flag validators tie to it on the master as well as
# the tserver, so these are release's defaults as one set.
ddl_flags="ysql_yb_ddl_transaction_block_enabled=true,\
enable_object_locking_for_table_locks=true,\
ysql_enable_concurrent_ddl=true,\
ysql_yb_enable_ddl_savepoint_support=true"
#
# Auto-analyze is off: the tests drop and recreate their databases, and a
# DROP DATABASE waits on a ProcSignalBarrier that auto-analyze backends stuck
# connecting to that database never absorb, so the reset hangs.
#
# ysql_yb_publish_ddl_queue lets a slot stream yb_xcluster_ddl_replication.ddl_queue,
# which the DDL replication tests (25x) need from a YugabyteDB publisher.  It
# has to be on masters and tservers alike.  The table exists only where a test
# creates the extension, and every test starts from fresh databases.
#
# max_logical_replication_workers must be >= 6 for 010_truncate.  wal_sender_timeout
# is what paces wait_for_catchup, which waits on a keepalive.
common_conf="yb_enable_pg_subscription=on,max_logical_replication_workers=6,\
yb_enable_replication_slot_exclusive_lock=on,wal_sender_timeout=6s,yb_enable_cbo=on"
#
# PULL=1 runs every apply worker in pull mode: it polls its slot with
# pg_logical_slot_peek_binary_changes, which the publisher serves only with the
# query API preview flag on.  Both clusters get both settings, since some tests
# replicate in both directions.
pull_flags=""
# EXTRA_PG_CONF adds comma-separated settings to both clusters, e.g. larger
# batch limits to run the suite under.
if [ -n "${EXTRA_PG_CONF:-}" ]; then
  common_conf="$common_conf,$EXTRA_PG_CONF"
fi
if [ "${PULL:-0}" = 1 ]; then
  common_conf="$common_conf,yb_subscription_pull_mode=on"
  pull_flags="allowed_preview_flags_csv={ysql_yb_enable_replication_slot_query_api},\
ysql_yb_enable_replication_slot_query_api=true,"
fi

start_one()
{
	local base_dir=$1 addr=$2 ri=$3 extra=$4 join=$5
	"$YUGABYTED" start \
		--base_dir="$base_dir" \
		--advertise_address="$addr" \
		${join:+--join="$join"} \
		--master_flags "master_auto_run_initdb=true,TEST_dcheck_for_missing_schema_packing=false,\
ysql_yb_enable_pg_subscription=true,ysql_yb_publish_ddl_queue=true,$ddl_flags" \
		--tserver_flags "${pull_flags}ysql_yb_enable_replication_commands=true,\
ysql_yb_enable_pg_subscription=true,\
ysql_yb_publish_ddl_queue=true,\
ysql_yb_use_commit_time_ht_in_replication=true,\
ysql_yb_default_replica_identity=$ri,\
TEST_dcheck_for_missing_schema_packing=false,\
cdc_enable_intra_transactional_before_image=true,\
ysql_enable_auto_analyze=false,\
$ddl_flags,\
ysql_num_shards_per_tserver=1,\
ysql_pg_conf_csv={$common_conf,yb_default_replica_identity=$ri$extra}"
}

# "yugabyted stop" cannot be trusted here: it dies with
#   TypeError: wait_until_stop() missing 1 required positional argument: 'pid'
# and returns having killed nothing, or having killed asynchronously.  Either
# way the next start loses the port race against the processes still shutting
# down and reports "default port(s) 5433 already in use", leaving one cluster
# up and one down.  So ask politely, then wait for the port to actually free,
# then insist.
stop_one()
{
	local base_dir=$1 addr=$2 i

	"$YUGABYTED" stop --base_dir="$base_dir" >/dev/null 2>&1 || true

	for i in $(seq 1 30); do
		ss -ltn 2>/dev/null | grep -q "$addr:5433" || return 0
		sleep 1
	done

	# Still listening after 30s: kill what belongs to this base_dir only.
	echo "  $addr:5433 still held after yugabyted stop; killing $base_dir processes"
	pkill -f "fs_data_dirs=$base_dir/data" 2>/dev/null || true
	for i in $(seq 1 30); do
		ss -ltn 2>/dev/null | grep -q "$addr:5433" || return 0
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
start_one "$PUB_DIR" "$PUB_ADDR" "$PUB_RI" ""

# The subscriber's own tables' replica identity does not affect apply, so it is
# held at DEFAULT in both modes to keep the publisher the only variable.
echo "Starting subscriber ($SUB_ADDR)${SUB_EXTRA:+, $SUB_EXTRA}..."
start_one "$SUB_DIR" "$SUB_ADDR" DEFAULT "$SUB_EXTRA" ""
for addr in $SUB_JOIN_ADDRS; do
	echo "Starting subscriber node $addr, joined to $SUB_ADDR..."
	start_one "$SUB_DIR-$addr" "$addr" DEFAULT "$SUB_EXTRA" "$SUB_ADDR"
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
if [ "$MODE" = yboutput ]; then
	"$YSQLSH" "host=$SUB_ADDR port=5433 user=yugabyte dbname=postgres" -t -A \
		-c "SELECT 'subscriber yb_subscription_use_yboutput=' || current_setting('yb_subscription_use_yboutput')"
fi
"$YSQLSH" "host=$SUB_ADDR port=5433 user=yugabyte dbname=postgres" -t -A \
	-c "SELECT 'subscriber yb_subscription_pull_mode=' || current_setting('yb_subscription_pull_mode')"
echo "Done."
