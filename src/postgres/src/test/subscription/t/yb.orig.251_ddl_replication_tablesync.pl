# Copyright (c) YugabyteDB, Inc.

# Replayed DDL and initial table synchronization never overlap.
#
# A table's copy reads the publisher at a snapshot that is ahead of the apply
# worker, so a DDL can be on either side of it:
#
# - Before the snapshot: the copied rows already have the new shape.  The copy
#   waits until the apply worker has replayed the DDL.
# - After the snapshot: the DDL waits until every table that has started its
#   copy is READY, and the tablesync worker's catch-up stops before the DDL's
#   transaction.
#
# See yb.orig.250_ddl_replication.pl for how the DDL reaches the subscriber and why
# a PostgreSQL publisher gets its queue rows written by hand.
use strict;
use warnings;
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node_publisher = PostgreSQL::Test::Cluster->new('publisher');
$node_publisher->init(allows_streaming => 'logical');
$node_publisher->start;

my $node_subscriber = PostgreSQL::Test::Cluster->new('subscriber');
$node_subscriber->init(allows_streaming => 'logical');
$node_subscriber->start;

if ($node_subscriber->safe_psql('postgres',
		"SELECT coalesce(current_setting('yb_subscription_replicate_ddl', true), 'missing')")
	eq 'missing')
{
	plan skip_all => 'subscriber was not built with yb_subscription_replicate_ddl';
}

my $pub_is_yb = $node_publisher->can('is_yb') && $node_publisher->is_yb;
my $queue     = 'yb_xcluster_ddl_replication.ddl_queue';
my $sub_user  = $node_subscriber->safe_psql('postgres', 'SELECT current_user');
my $query_id  = 0;

# The statement that queues $ddl on a PostgreSQL publisher, to run in the same
# transaction as $ddl.  Empty for a YugabyteDB publisher, which queues it itself.
sub queue_row
{
	my ($ddl) = @_;
	return '' if $pub_is_yb;

	$query_id++;
	return qq{
		INSERT INTO $queue VALUES (
			(extract(epoch FROM clock_timestamp()) * 1000000)::bigint, $query_id,
			jsonb_build_object('version', 1, 'query', \$tap_ddl\$$ddl\$tap_ddl\$,
				'command_tag', 'DDL', 'user', '$sub_user', 'schema', 'public',
				'new_rel_map', '[]'::jsonb));
	};
}

# Runs one DDL on the publisher, as its own transaction.
sub pub_ddl
{
	my ($ddl) = @_;
	my $row = queue_row($ddl);
	$node_publisher->safe_psql('postgres', $row eq '' ? $ddl : "BEGIN; $ddl; $row COMMIT;");
	return;
}

sub sub_query
{
	return $node_subscriber->safe_psql('postgres', $_[0]);
}

sub set_sub_guc
{
	my ($name, $value) = @_;
	my $action = defined $value ? "SET $name = $value" : "RESET $name";
	sub_query(
		"DO \$\$ BEGIN EXECUTE format('ALTER DATABASE %I $action', current_database()); END \$\$");
	return;
}

sub not_ready_count
{
	my ($sub) = @_;
	return sub_query(
		"SELECT count(*) FROM pg_subscription_rel r JOIN pg_subscription s ON s.oid = r.srsubid WHERE s.subname = '$sub' AND r.srsubstate <> 'r'"
	);
}

sub no_sync_slot_left
{
	my ($name) = @_;
	ok( $node_publisher->poll_query_until('postgres',
			"SELECT count(*) = 0 FROM pg_replication_slots WHERE slot_name LIKE 'pg\\_%\\_sync\\_%'"),
		$name);
}

if ($pub_is_yb)
{
	$node_publisher->safe_psql('postgres', q{
		CREATE EXTENSION yb_xcluster_ddl_replication;
		DO $$ BEGIN EXECUTE format(
			'ALTER DATABASE %I SET yb_xcluster_ddl_replication.TEST_replication_role_override = ''SOURCE''',
			current_database()); END $$;
	});
}
else
{
	$node_publisher->safe_psql('postgres', qq{
		CREATE SCHEMA yb_xcluster_ddl_replication;
		CREATE TABLE $queue (ddl_end_time bigint NOT NULL, query_id bigint NOT NULL,
			yb_data jsonb NOT NULL, PRIMARY KEY (ddl_end_time, query_id));
	});
}
$node_subscriber->safe_psql('postgres', 'CREATE EXTENSION yb_xcluster_ddl_replication');

my $tables = q{
	CREATE TABLE tab_before (a int PRIMARY KEY, b text);
	CREATE TABLE tab_gone (a int PRIMARY KEY);
};
$node_publisher->safe_psql('postgres', qq{
	$tables
	INSERT INTO tab_before VALUES (1, 'one'), (2, 'two');
	INSERT INTO tab_gone VALUES (1);
	CREATE PUBLICATION tap_pub_ddl_sync FOR ALL TABLES;
});
$node_subscriber->safe_psql('postgres', $tables);

if ($pub_is_yb
	&& $node_publisher->safe_psql('postgres',
		"SELECT count(*) FROM pg_publication_tables WHERE schemaname = 'yb_xcluster_ddl_replication'")
	eq '0')
{
	plan skip_all => 'the YugabyteDB publisher does not publish its DDL queue';
}

# The workers and CREATE SUBSCRIPTION read the database setting when they start.
$node_subscriber->safe_psql('postgres',
	"DO \$\$ BEGIN EXECUTE format('ALTER DATABASE %I SET yb_subscription_replicate_ddl = on', current_database()); END \$\$"
);
my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';

# DDL before the copies' snapshots: tab_before gets a column and tab_gone is
# dropped.  The slot is created first, so both DDLs are in the apply worker's
# stream; no table starts its copy until the subscription is enabled.
my $sub = 'tap_sub_ddl_sync';
$node_subscriber->safe_psql('postgres', qq{
	CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_ddl_sync WITH (enabled = false);
});

pub_ddl('ALTER TABLE tab_before ADD COLUMN c int DEFAULT 5');
$node_publisher->safe_psql('postgres', "INSERT INTO tab_before VALUES (3, 'three', 33)");
pub_ddl('DROP TABLE tab_gone');

$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION $sub ENABLE");

# tab_before is copied with the new column, into a table that must have it by
# then.
ok( $node_subscriber->poll_query_until('postgres',
		"SELECT srsubstate = 'r' FROM pg_subscription_rel WHERE srrelid = 'tab_before'::regclass"),
	'a table altered before its copy synchronizes');
is( sub_query("SELECT string_agg(a || '/' || b || '/' || c, ',' ORDER BY a) FROM tab_before"),
	'1/one/5,2/two/5,3/three/33',
	'its copy has the column the DDL added');

# tab_gone no longer exists on the publisher: its copy can never run, and the
# replayed DROP takes the table's synchronization state with it.
ok( $node_subscriber->poll_query_until('postgres', "SELECT to_regclass('tab_gone') IS NULL"),
	'a table dropped before its copy is dropped');
is(not_ready_count($sub), '0', 'and leaves no table waiting to synchronize');
no_sync_slot_left('no tablesync slot is left on the publisher, the dropped table\'s included');

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");

# DDL after a copy's snapshot.  The next subscription copies only tab_slow, so
# the copy held below is the only one in flight.
#
# A DDL commits on the publisher only after the copy of each table it touches,
# so the DDL here is on another table.  Its transaction also writes tab_slow,
# which the catch-up must leave to the apply worker.
$node_publisher->safe_psql('postgres', q{
	DROP TABLE tab_before;
	CREATE TABLE tab_slow (a int PRIMARY KEY, b text);
	INSERT INTO tab_slow SELECT i, 'b' || i FROM generate_series(1, 3) i;
});

# The trigger holds the copy of tab_slow until the gate file exists.  The
# subscriber runs on this host, so it sees the file.
my $gate = PostgreSQL::Test::Utils::tempdir() . '/tab_slow_gate';
$node_subscriber->safe_psql('postgres', qq{
	DROP TABLE tab_before;
	CREATE TABLE tab_slow (a int PRIMARY KEY, b text);
	CREATE FUNCTION tab_slow_delay() RETURNS trigger LANGUAGE plpgsql AS \$\$
	BEGIN
		RAISE LOG 'tab_slow copies row %', NEW.a;
		FOR i IN 1..600 LOOP
			EXIT WHEN (pg_stat_file('$gate', true)).modification IS NOT NULL;
			PERFORM pg_sleep(0.5);
		END LOOP;
		RETURN NEW;
	END \$\$;
	CREATE TRIGGER tab_slow_delay BEFORE INSERT ON tab_slow
		FOR EACH ROW EXECUTE FUNCTION tab_slow_delay();
	ALTER TABLE tab_slow ENABLE ALWAYS TRIGGER tab_slow_delay;
});

my $log_offset = -s $node_subscriber->logfile;
$sub = 'tap_sub_ddl_sync2';
$node_subscriber->safe_psql('postgres', qq{
	CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_ddl_sync;
});
$node_subscriber->wait_for_log(qr/tab_slow copies row/, $log_offset);

my $ddl = 'CREATE TABLE tab_other (a int PRIMARY KEY)';
$node_publisher->safe_psql('postgres', qq{
	UPDATE tab_slow SET b = 'changed' WHERE a = 1;
	BEGIN;
	INSERT INTO tab_slow VALUES (100, 'before the DDL');
	$ddl;
	@{[ queue_row($ddl) ]}
	INSERT INTO tab_slow VALUES (101, 'after the DDL');
	COMMIT;
	INSERT INTO tab_slow VALUES (102, 'later');
});

$node_subscriber->wait_for_log(
	qr/waits for table synchronization before a replicated DDL/, $log_offset);
pass('a DDL waits for a table that has started its copy');
append_to_file($gate, '');

$node_subscriber->wait_for_log(qr/stops before a replicated DDL/, $log_offset);
pass('the catch-up stops before the DDL\'s transaction');

ok( $node_subscriber->poll_query_until('postgres',
		"SELECT count(*) = 1 FROM tab_slow WHERE a = 102"),
	'replication continues after the DDL');
is(sub_query("SELECT to_regclass('tab_other') IS NOT NULL"), 't', 'the DDL ran');
is( sub_query("SELECT string_agg(a || '/' || b, ',' ORDER BY a) FROM tab_slow"),
	'1/changed,2/b2,3/b3,100/before the DDL,101/after the DDL,102/later',
	'the table has the copy, the catch-up and every row of the DDL\'s transaction, once');
is(not_ready_count($sub), '0', 'every table is READY');
no_sync_slot_left('no tablesync slot is left on the publisher');

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");

# A table dropped while its tablesync worker waits for a lock on it.  The apply
# worker stops that worker before it runs the DROP, whatever lock it waits for,
# and removes the table's synchronization state.  Without
# yb_tablesync_fast_path the worker waits in DATASYNC; with it, in INIT.
$node_publisher->safe_psql('postgres', q{
	DROP TABLE tab_slow, tab_other;
	CREATE TABLE tab_alive (a int PRIMARY KEY);
});
$node_subscriber->safe_psql('postgres', q{
	DROP TABLE tab_slow, tab_other;
	CREATE TABLE tab_alive (a int PRIMARY KEY);
});
for my $mode ([ 'off', 'd' ], [ 'on', 'i' ])
{
	my ($fast_path, $state) = @$mode;

	set_sub_guc('yb_tablesync_fast_path', $fast_path);
	$node_publisher->safe_psql('postgres', q{
		CREATE TABLE tab_held (a int PRIMARY KEY);
		INSERT INTO tab_held VALUES (1);
	});
	sub_query('CREATE TABLE tab_held (a int PRIMARY KEY); TRUNCATE tab_alive');

	# Conflicts with the tablesync worker's lock but not with CREATE
	# SUBSCRIPTION's.
	my $holder = $node_subscriber->background_psql('postgres');
	$holder->query_safe('BEGIN');
	$holder->query_safe('LOCK TABLE tab_held IN SHARE ROW EXCLUSIVE MODE');

	$sub = "tap_sub_ddl_held_$fast_path";
	sub_query(
		"CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr' PUBLICATION tap_pub_ddl_sync");
	my $worker =
	  "FROM pg_stat_subscription WHERE subname = '$sub' AND relid = 'tab_held'::regclass AND pid IS NOT NULL";
	$node_subscriber->poll_query_until('postgres', qq{
		SELECT srsubstate = '$state' AND (SELECT count(*) = 1 $worker)
		FROM pg_subscription_rel WHERE srrelid = 'tab_held'::regclass})
	  or die "the tablesync worker did not start (fast path $fast_path)";

	# The state is the one before the wait; give the worker time to get there.
	sleep 3;
	pub_ddl('DROP TABLE tab_held');
	ok($node_subscriber->poll_query_until('postgres', "SELECT count(*) = 0 $worker"),
		"the waiting tablesync worker is stopped (fast path $fast_path)");
	$holder->query_safe('COMMIT');
	$holder->quit;

	ok( $node_subscriber->poll_query_until('postgres', "SELECT to_regclass('tab_held') IS NULL"),
		"the table is dropped (fast path $fast_path)");
	$node_publisher->safe_psql('postgres',
		'DELETE FROM tab_alive; INSERT INTO tab_alive VALUES (1)');
	ok( $node_subscriber->poll_query_until('postgres',
			"SELECT count(*) = 1 FROM tab_alive WHERE a = 1"),
		"replication continues (fast path $fast_path)");
	ok( $node_subscriber->poll_query_until('postgres',
			"SELECT count(*) = 0 FROM pg_subscription_rel WHERE srsubstate <> 'r'"),
		"no table waits to synchronize (fast path $fast_path)");
	no_sync_slot_left("no tablesync slot is left (fast path $fast_path)");
	is( sub_query(
			"SELECT count(*) FROM pg_replication_origin WHERE roname ~ '^pg_[0-9]+_[0-9]+\$'"),
		'0',
		"no tablesync origin is left (fast path $fast_path)");
	sub_query("DROP SUBSCRIPTION $sub");
}
set_sub_guc('yb_tablesync_fast_path', undef);
$node_subscriber->safe_psql('postgres',
	"DO \$\$ BEGIN EXECUTE format('ALTER DATABASE %I RESET yb_subscription_replicate_ddl', current_database()); END \$\$"
);

done_testing();
