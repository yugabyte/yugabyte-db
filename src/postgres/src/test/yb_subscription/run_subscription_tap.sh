#!/bin/bash
# Run the PostgreSQL subscription TAP tests against an external subscriber
# (yugabyted) and an external publisher (Postgres, or another yugabyted).
#
# The tests are in src/test/subscription/t.  Most run unmodified; a test that
# needed adaptation has a port, yb.port.NAME.pl, which runs in place of NAME.pl,
# so diffing the two shows what YugabyteDB required.  yb.orig.*.pl are
# YugabyteDB's own.
#
# Nothing upstream is edited, not even a use line: YbSubscriptionCommon is
# loaded with -M, and it patches Cluster->new() before the test body runs.

set -e
YB_SRC="${YB_SRC_ROOT:-$(cd "$(dirname "$0")/../../../../.." && pwd)}"
PG_PSQL="${PG_PUBLISHER_PSQL_PATH:-psql}"
PG_CONN="${PG_PUBLISHER_CONNSTR:-host=127.0.0.1 port=5432 user=$USER}"
# Use host from "yugabyted status" (often not 127.0.0.1). Override with YB_SUBSCRIBER_CONNSTR.
YB_CONN="${YB_SUBSCRIBER_CONNSTR:-host=127.0.0.1 port=5433 user=yugabyte dbname=yugabyte}"

YB_TEST_DIR="$YB_SRC/src/postgres/src/test/yb_subscription"
PG_TEST_DIR="$YB_SRC/src/postgres/src/test/subscription"
PERL_LIB="$YB_SRC/src/postgres/src/test/perl"

# Put the directories of the clients the caller named first on PATH.  Only a
# value with a directory in it: an empty PATH entry means the current directory.
for client in "${YB_YSQLSH_PATH:-}" "${PG_PUBLISHER_PSQL_PATH:-}"; do
	case "$client" in */*) PATH="${client%/*}:$PATH" ;; esac
done
export PATH
export PG_PUBLISHER_CONNSTR="$PG_CONN"
export PG_PUBLISHER_PSQL_PATH="$PG_PSQL"
export YB_SUBSCRIBER_CONNSTR="$YB_CONN"
export YB_YSQLSH_PATH="${YB_YSQLSH_PATH:-$YB_SRC/build/latest/postgres/bin/ysqlsh}"
export TESTDIR="${TESTDIR:-${TEST_TMPDIR:-/tmp}/yb_subscription_tap/check}"
mkdir -p "$TESTDIR"

# The PostgreSQL test modules take their data and log directories from these.
# Unset, both are relative to the current directory, which the server does not
# share: a test that hands the server a path under tempdir() points it nowhere.
export TESTDATADIR="${TESTDATADIR:-$TESTDIR/tmp_check}"
export TESTLOGDIR="${TESTLOGDIR:-$TESTDIR/log}"
mkdir -p "$TESTDATADIR" "$TESTLOGDIR"

# The upstream tests run with FATAL warnings and read some configure settings
# from the environment, as the PostgreSQL makefiles export them; an unset one
# kills the test instead of skipping it.  Take them from the build.
PG_MAKEFILE_GLOBAL="$YB_SRC/build/latest/postgres_build/src/Makefile.global"
pg_configure_var()
{
	sed -n "s/^$1[[:space:]]*=[[:space:]]*//p" "$PG_MAKEFILE_GLOBAL" 2>/dev/null | head -1
}
export with_icu="${with_icu:-$(pg_configure_var with_icu)}"
export with_icu="${with_icu:-no}"
export enable_injection_points="${enable_injection_points:-$(pg_configure_var enable_injection_points)}"
export enable_injection_points="${enable_injection_points:-no}"

# Load the harness without touching the upstream tests.  -M runs before the
# script body, so Cluster->new() is already patched by the time a test calls it.
# This goes through prove --exec rather than PERL5OPT: PERL5OPT would also apply
# to prove itself, which then runs the harness's load-time database reset in the
# runner process and dies before any test starts.
PERL_EXEC="perl -I$PERL_LIB -I$YB_TEST_DIR -MYbSubscriptionCommon"

# Say which two servers this is about to use, and refuse the one combination that
# is always a mistake.  Both connection strings have defaults, so forgetting to
# export them does not fail: the publisher quietly falls back to a local
# PostgreSQL on 5432 and the subscriber to 127.0.0.1:5433, which is usually the
# publisher cluster.  A run like that replicates the wrong direction between the
# wrong servers and still reports passes, so print the endpoints and stop if they
# are the same server.
pub_endpoint=$(echo "$PG_CONN" | grep -oE 'host=[^ ]+|port=[0-9]+' | sort | tr '\n' ' ')
sub_endpoint=$(echo "$YB_CONN" | grep -oE 'host=[^ ]+|port=[0-9]+' | sort | tr '\n' ' ')
pub_version=$("$PG_PSQL" "$PG_CONN" -t -A -c "SELECT version()" 2>/dev/null | head -1)
case "$pub_version" in
	*-YB-*) pub_kind="YugabyteDB" ;;
	PostgreSQL*) pub_kind="PostgreSQL" ;;
	*) pub_kind="unreachable" ;;
esac
echo "Publisher  ($pub_kind): $PG_CONN"
echo "Subscriber (YugabyteDB): $YB_CONN"
if [ "$pub_endpoint" = "$sub_endpoint" ]; then
	echo "ERROR: publisher and subscriber are the same server ($pub_endpoint)." >&2
	echo "  Export PG_PUBLISHER_CONNSTR and YB_SUBSCRIBER_CONNSTR explicitly." >&2
	exit 1
fi
if [ "$pub_kind" = unreachable ]; then
	echo "ERROR: cannot reach the publisher at $PG_CONN with $PG_PSQL." >&2
	exit 1
fi

# Require subscription enabled on the subscriber (the ysql_yb_enable_pg_subscription gflag).
SUB_OK=$("$YB_YSQLSH_PATH" "$YB_CONN" -t -A -c "SELECT current_setting('yb_enable_pg_subscription', true);" 2>/dev/null || echo "off")
if [ "$SUB_OK" != "on" ]; then
  echo "ERROR: yb_enable_pg_subscription is not 'on' on the subscriber. Start yugabyted with:"
  echo "  yugabyted start --tserver_flags 'ysql_yb_enable_pg_subscription=true' (or use start_yb_clusters.sh)"
  echo "Then stop and restart the cluster if it was started without this flag."
  exit 1
fi

# 010_truncate asks for 6 via append_conf, which cannot raise a PGC_POSTMASTER
# setting on a running server.  Without it the last subscription never gets a
# tablesync worker and the test waits forever instead of failing.
WORKERS=$("$YB_YSQLSH_PATH" "$YB_CONN" -t -A -c "SELECT current_setting('max_logical_replication_workers');" 2>/dev/null || echo 0)
if [ "${WORKERS:-0}" -lt 6 ]; then
  echo "WARNING: max_logical_replication_workers is ${WORKERS:-unknown}, want >= 6."
  echo "  Tests that create several subscriptions (010_truncate) will hang in sync."
  echo "  Restart the subscriber with:"
  echo "    --tserver_flags 'ysql_pg_conf_csv={yb_enable_pg_subscription=on,max_logical_replication_workers=6}'"
fi

# YbExternalNode finds a server's log through pg_current_logfile(), which is empty
# unless logging_collector is on.  Tests that wait for a publisher log line
# (001_rep_changes, 031_column_list) then time out instead of failing.
PUB_LOG=$("$PG_PSQL" "$PG_CONN" -t -A -c \
	"SELECT CASE WHEN pg_current_logfile() IS NULL THEN ''
	             WHEN pg_current_logfile() LIKE '/%' THEN pg_current_logfile()
	             ELSE current_setting('data_directory') || '/' || pg_current_logfile() END" \
	2>/dev/null || true)
if [ -z "$PUB_LOG" ] || [ ! -r "$PUB_LOG" ]; then
  echo "WARNING: the publisher's log is not readable here (${PUB_LOG:-logging_collector is off})."
  echo "  Tests that wait for a publisher log line (001_rep_changes, 031_column_list) will time out."
  echo "  Run the publisher on this host with logging_collector = on (a restart)."
fi

# Resolve each requested test to its port when there is one, and to the
# untouched upstream file otherwise.  With no arguments, run everything.
resolve()
{
	local name
	name=$(basename "$1")
	if [ -f "$PG_TEST_DIR/t/yb.port.$name" ]; then
		echo "$PG_TEST_DIR/t/yb.port.$name"
	else
		echo "$PG_TEST_DIR/t/$name"
	fi
}

tests=()
if [ $# -eq 0 ]; then
	for f in "$PG_TEST_DIR"/t/*.pl; do
		b=$(basename "$f")
		case "$b" in
			# Run in its upstream file's place, by resolve, unless that is gone.
			yb.port.*) [ -f "$PG_TEST_DIR/t/${b#yb.port.}" ] || tests+=("$f") ;;
			yb.orig.*) tests+=("$f") ;;
			*) tests+=("$(resolve "$f")") ;;
		esac
	done
else
	for t in "$@"; do tests+=("$(resolve "$t")"); done
fi

echo "Running ${#tests[@]} subscription TAP test(s)..."
cd "$YB_TEST_DIR"
prove --exec "$PERL_EXEC" -v "${tests[@]}"
echo "Done."
