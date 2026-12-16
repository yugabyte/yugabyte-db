# Copyright (c) YugabyteDB, Inc.

# A table sync left in FINISHEDCOPY resumes on another node of the subscriber.
#
# The new tablesync worker streams from the slot the old one created on a
# different node, finding it by name, and catches up at least to where the
# restarted apply worker already is, although that worker has received nothing
# yet.  TestPgSubscriptionHybridTime#testTableSyncResumesFromCopyPosition covers
# the resume on one node.
#
# Manual only: it needs a subscriber with more than one node, which the JUnit
# wrapper does not start.  Start the clusters with SUB_JOIN_ADDRS set, for
# example SUB_JOIN_ADDRS=127.0.0.3 ./start_yb_clusters.sh.  With one node the
# test skips.
#
# Triggers on the subscriber's table hold the copy, and then catch-up, on the
# rows marked 'hold' until the test opens the matching gate.
use strict;
use warnings;
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;
use Time::HiRes qw(usleep);

my $node_publisher = PostgreSQL::Test::Cluster->new('publisher');
$node_publisher->init(allows_streaming => 'logical');
$node_publisher->start;

my $node_subscriber = PostgreSQL::Test::Cluster->new('subscriber');
$node_subscriber->init(allows_streaming => 'logical');
$node_subscriber->start;

my $sub = 'tap_sub_slot_name';

# One handle per subscriber node.  Workers and pg_stat_subscription are local
# to the node that runs them.
my @nodes;
foreach my $host (split /\n/,
	$node_subscriber->safe_psql('postgres', "SELECT host FROM yb_servers() ORDER BY host"))
{
	(my $connstr = $ENV{YB_SUBSCRIBER_CONNSTR}) =~ s/\bhost=\S+/host=$host/;
	$connstr =~ s/\bdbname=\S+//;
	push @nodes, YbExternalNode->new($connstr, "subscriber_$host");
}
plan skip_all => 'needs a subscriber with more than one node (SUB_JOIN_ADDRS)'
  if @nodes < 2;

sub apply_worker_count
{
	my ($node) = @_;
	my ($ret, $stdout) = $node->psql('postgres',
		"SELECT count(*) FROM pg_stat_subscription "
		  . "WHERE subname = '$sub' AND relid IS NULL AND pid IS NOT NULL");
	return defined($stdout) && $stdout =~ /^1$/ ? 1 : 0;
}

# The index of the node running the apply worker.  Two launchers can each start
# one before the advisory lock settles which keeps it, so wait until the same
# single node reports it twice.
sub owner
{
	my $last = -1;
	foreach (1 .. 10 * $PostgreSQL::Test::Utils::timeout_default)
	{
		my @with = grep { apply_worker_count($nodes[$_]) } 0 .. $#nodes;
		if (@with == 1)
		{
			return $with[0] if $with[0] == $last;
			$last = $with[0];
		}
		else
		{
			$last = -1;
		}
		usleep(100_000);
	}
	die "no single node runs the apply worker";
}

sub wait_for_held_worker
{
	my ($node) = @_;
	$node->poll_query_until('postgres',
		"SELECT count(*) = 1 FROM pg_stat_activity "
		  . "WHERE backend_type = 'logical replication tablesync worker' AND wait_event = 'PgSleep'")
	  or die "no worker reached a held row";
}

$node_publisher->safe_psql('postgres', q{
	CREATE TABLE tab_marker (a int PRIMARY KEY);
	CREATE TABLE tab_sync (a int PRIMARY KEY, b text);
	INSERT INTO tab_sync VALUES (1, 'hold');
	INSERT INTO tab_sync SELECT g, 'copied' FROM generate_series(2, 10) g;
	CREATE PUBLICATION tap_pub_slot_name FOR TABLE tab_marker;
});

# ENABLE ALWAYS because the workers run with session_replication_role =
# replica, and an empty search_path, hence public.tab_gate.  The wait is
# bounded so a failed run cannot hold a worker forever.
$node_subscriber->safe_psql('postgres', q{
	CREATE TABLE tab_marker (a int PRIMARY KEY);
	CREATE TABLE tab_sync (a int PRIMARY KEY, b text);
	CREATE TABLE tab_gate (a int PRIMARY KEY);
	CREATE FUNCTION tab_sync_hold() RETURNS trigger LANGUAGE plpgsql AS $$
	BEGIN
		FOR i IN 1..1200 LOOP
			EXIT WHEN EXISTS (SELECT 1 FROM public.tab_gate WHERE a = NEW.a);
			PERFORM pg_sleep(0.1);
		END LOOP;
		RETURN NEW;
	END $$;
	CREATE TRIGGER tab_sync_hold BEFORE INSERT ON tab_sync
		FOR EACH ROW WHEN (NEW.b = 'hold') EXECUTE FUNCTION tab_sync_hold();
	ALTER TABLE tab_sync ENABLE ALWAYS TRIGGER tab_sync_hold;
});

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr' "
	  . "PUBLICATION tap_pub_slot_name");

# tab_sync is added once tab_marker is ready: moving a table to READY drops
# its origin, which can wait for a copy in progress to commit.
$node_subscriber->poll_query_until('postgres',
	"SELECT srsubstate = 'r' FROM pg_subscription_rel "
	  . "WHERE srrelid = 'tab_marker'::regclass")
  or die "tab_marker did not become ready";
$node_publisher->safe_psql('postgres',
	"ALTER PUBLICATION tap_pub_slot_name ADD TABLE tab_sync");
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION $sub REFRESH PUBLICATION");

my $first_owner = owner();
wait_for_held_worker($nodes[$first_owner]);

my $relid = $node_subscriber->safe_psql('postgres',
	"SELECT 'tab_sync'::regclass::oid");
my $sync_slots =
  "FROM pg_replication_slots WHERE slot_name ~ '^pg_[0-9]+_sync_${relid}_'";

# Committed after the copy's snapshot, so left to catch-up, where the first is
# held too.  The tablesync worker catches up to where the apply worker is, so
# that has to be past these commits before the copy is released.
$node_publisher->safe_psql('postgres', "INSERT INTO tab_sync VALUES (11, 'hold')");
$node_publisher->safe_psql('postgres', "INSERT INTO tab_sync VALUES (12, 'late')");
$node_publisher->safe_psql('postgres', "INSERT INTO tab_marker VALUES (1)");
$node_subscriber->poll_query_until('postgres', "SELECT count(*) = 1 FROM tab_marker")
  or die "the apply worker did not pass the commit made during the copy";

$node_subscriber->safe_psql('postgres', "INSERT INTO tab_gate VALUES (1)");
$node_subscriber->poll_query_until('postgres',
	"SELECT srsubstate = 'f' FROM pg_subscription_rel WHERE srrelid = $relid")
  or die "the copy did not finish";
wait_for_held_worker($nodes[$first_owner]);

# Restart the subscription from another node: its launcher is
# the one woken by the ENABLE, so its apply worker normally gets the lock.  The
# apply worker is waiting for the held catch-up and does not see the DISABLE,
# so it is terminated; it takes its tablesync worker with it.
my $other = $nodes[($first_owner + 1) % @nodes];
my $new_owner = $first_owner;
my $still_finishedcopy;
foreach (1 .. 5)
{
	$other->safe_psql('postgres', "ALTER SUBSCRIPTION $sub DISABLE");
	$nodes[$new_owner]->safe_psql('postgres',
		"SELECT pg_terminate_backend(pid) FROM pg_stat_subscription "
		  . "WHERE subname = '$sub' AND relid IS NULL AND pid IS NOT NULL");
	$nodes[$new_owner]->poll_query_until('postgres',
		"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = '$sub' AND pid IS NOT NULL")
	  or die "the workers did not exit";
	$node_subscriber->safe_psql('postgres',
		"INSERT INTO tab_gate VALUES (11) ON CONFLICT DO NOTHING");
	$still_finishedcopy = $node_subscriber->safe_psql('postgres',
		"SELECT srsubstate FROM pg_subscription_rel WHERE srrelid = $relid");
	$other->safe_psql('postgres', "ALTER SUBSCRIPTION $sub ENABLE");
	$new_owner = owner();
	last if $new_owner != $first_owner;
}
die "the apply worker never moved to another node"
  if $new_owner == $first_owner;
note("apply worker moved from " . $nodes[$first_owner]->name . " to " . $nodes[$new_owner]->name);

is($still_finishedcopy, 'f',
	'the table was in FINISHEDCOPY when the subscription restarted');

my $synced = $node_subscriber->poll_query_until('postgres',
	"SELECT srsubstate IN ('s', 'r') FROM pg_subscription_rel WHERE srrelid = $relid");
ok($synced, 'the new tablesync worker found the slot and finished the sync');

SKIP:
{
	skip 'the table never synchronized', 2 unless $synced;

	ok( $node_publisher->poll_query_until('postgres', "SELECT count(*) = 0 $sync_slots"),
		'the tablesync slot was dropped');

	is( $node_subscriber->safe_psql('postgres',
			"SELECT b, count(*) FROM tab_sync GROUP BY b ORDER BY b"),
		"copied|9\nhold|2\nlate|1",
		'the rows committed during the copy were applied');
}

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");

done_testing();
