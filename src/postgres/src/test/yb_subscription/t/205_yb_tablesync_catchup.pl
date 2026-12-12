# Copyright (c) YugabyteDB, Inc.

# A tablesync worker applies the transactions committed to its table while the
# copy ran.  Their first BEGIN is where the worker first reads the subscription
# progress table, outside any transaction, and that lookup used to crash it and
# take every backend on the node down with it.  The table was then marked
# synchronized without those transactions.
#
# A trigger on the subscriber's table holds the copy open.  The test commits to
# the table on the publisher meanwhile and lets the apply worker move past
# those commits before releasing the copy, so it is the tablesync worker that
# has to stream them.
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

$node_publisher->safe_psql('postgres', q{
	CREATE TABLE tab_marker (a int PRIMARY KEY);
	CREATE TABLE tab_sync (a int PRIMARY KEY, b text);
	INSERT INTO tab_sync SELECT g, 'copied' FROM generate_series(1, 10) g;
	CREATE PUBLICATION tap_pub_catchup FOR TABLE tab_marker;
});

# ENABLE ALWAYS because the worker runs with session_replication_role =
# replica, and an empty search_path, hence public.tab_gate.  The wait is
# bounded so a failed run cannot hold a worker forever.
$node_subscriber->safe_psql('postgres', q{
	CREATE TABLE tab_marker (a int PRIMARY KEY);
	CREATE TABLE tab_sync (a int PRIMARY KEY, b text);
	CREATE TABLE tab_gate (open bool);
	CREATE FUNCTION tab_sync_hold() RETURNS trigger LANGUAGE plpgsql AS $$
	BEGIN
		FOR i IN 1..1200 LOOP
			EXIT WHEN EXISTS (SELECT 1 FROM public.tab_gate);
			PERFORM pg_sleep(0.1);
		END LOOP;
		RETURN NEW;
	END $$;
	CREATE TRIGGER tab_sync_hold BEFORE INSERT ON tab_sync
		FOR EACH ROW WHEN (NEW.a = 1) EXECUTE FUNCTION tab_sync_hold();
	ALTER TABLE tab_sync ENABLE ALWAYS TRIGGER tab_sync_hold;
});

# The postmaster restarts the launcher only when it reinitializes after a
# crash, so its pid tells whether one happened.
my $launcher_pid =
  "SELECT pid FROM pg_stat_activity WHERE backend_type = 'logical replication launcher'";
my $launcher = $node_subscriber->safe_psql('postgres', $launcher_pid);

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION tap_sub_catchup CONNECTION '$publisher_connstr' "
	  . "PUBLICATION tap_pub_catchup");

# tab_sync is added once tab_marker is ready: moving a table to READY drops
# its origin, which can wait for a copy in progress to commit.
$node_subscriber->poll_query_until('postgres',
	"SELECT srsubstate = 'r' FROM pg_subscription_rel "
	  . "WHERE srrelid = 'tab_marker'::regclass")
  or die "tab_marker did not become ready";
$node_publisher->safe_psql('postgres',
	"ALTER PUBLICATION tap_pub_catchup ADD TABLE tab_sync");
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_catchup REFRESH PUBLICATION");

# A worker sleeping in the trigger has read the first row, so the copy's
# snapshot is taken and later commits are left to catch-up.
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 1 FROM pg_stat_activity "
	  . "WHERE backend_type = 'logical replication tablesync worker' AND wait_event = 'PgSleep'")
  or die "the tablesync worker never reached the held row";

$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_sync VALUES (11, 'streamed')");
$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_sync VALUES (12, 'streamed')");

# The tablesync worker catches up to where the apply worker is, so that has to
# be past the commits above.
$node_publisher->safe_psql('postgres', "INSERT INTO tab_marker VALUES (1)");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 1 FROM tab_marker")
  or die "the apply worker did not pass the commits made during the copy";

$node_subscriber->safe_psql('postgres', "INSERT INTO tab_gate VALUES (true)");

my $synced = $node_subscriber->poll_query_until('postgres',
	"SELECT srsubstate IN ('s', 'r') FROM pg_subscription_rel "
	  . "WHERE srrelid = 'tab_sync'::regclass");
ok($synced, 'the tablesync worker caught up');

SKIP:
{
	skip 'the table never synchronized', 2 unless $synced;

	is( $node_subscriber->safe_psql('postgres',
			"SELECT b, count(*) FROM tab_sync GROUP BY b ORDER BY b"),
		"copied|10\nstreamed|2",
		'transactions committed during the copy were applied once');
	is($node_subscriber->safe_psql('postgres', $launcher_pid),
		$launcher, 'no worker took the node down');
}

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub_catchup");

done_testing();
