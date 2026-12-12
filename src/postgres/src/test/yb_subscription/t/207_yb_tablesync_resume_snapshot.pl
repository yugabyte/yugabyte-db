# Copyright (c) YugabyteDB, Inc.

# A tablesync worker that resumes from FINISHEDCOPY has to catch up at least to
# the snapshot its copy was taken at.  On PostgreSQL the origin keeps that
# position across a restart.  On YugabyteDB the origin's progress is in memory
# and is reset when the worker resumes, so the only target left is the apply
# worker's position, and an apply worker that has not committed anything yet
# has none: the table is marked synchronized at 0, and the apply worker goes on
# to apply transactions that committed before the snapshot, which the copy
# already holds.
#
# To get there the apply worker needs a transaction pending that commits
# before the copy's snapshot, and has to restart with the table in FINISHEDCOPY
# without having committed anything.  A trigger holds it on an earlier
# transaction to another table, and a second one holds the copy until then.
# After a restart the apply worker either starts, or answers, the tablesync
# worker before it receives the held transaction again, or it does not, so
# each restart is repeated until it went the way the test needs.
#
# The subscriber's table has no primary key, so that a transaction applied
# twice shows as a second row instead of an apply worker that fails forever.
#
# Workers are looked up on the node the test connects to: run this against a
# single-node subscriber.  It needs a YugabyteDB publisher: a PostgreSQL one
# resends the held transaction before the apply worker can answer the resumed
# tablesync worker, every time, so the state above is never reached.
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

if (!($node_publisher->can('is_yb') && $node_publisher->is_yb))
{
	plan skip_all => 'needs a YugabyteDB publisher; see the comment at the top';
}

my $sub = 'tap_sub_resume';

# Whether the apply worker (or else the tablesync worker) is held by a trigger.
sub held
{
	my ($worker) = @_;
	my $relid = $worker eq 'apply' ? 'IS NULL' : 'IS NOT NULL';
	return $node_subscriber->safe_psql('postgres',
		"SELECT count(*) FROM pg_stat_subscription s JOIN pg_stat_activity a USING (pid) "
		  . "WHERE s.subname = '$sub' AND s.relid $relid AND a.wait_event = 'PgSleep'") eq '1';
}

sub wait_until
{
	my ($condition, $seconds) = @_;
	foreach (1 .. 10 * $seconds)
	{
		return 1 if $condition->();
		usleep(100_000);
	}
	return 0;
}

# A held apply worker does not see the DISABLE, so it is terminated; it takes
# its tablesync worker with it.
sub restart_subscription
{
	$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION $sub DISABLE");
	$node_subscriber->safe_psql('postgres',
		"SELECT pg_terminate_backend(pid) FROM pg_stat_subscription "
		  . "WHERE subname = '$sub' AND relid IS NULL AND pid IS NOT NULL");
	$node_subscriber->poll_query_until('postgres',
		"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = '$sub' AND pid IS NOT NULL")
	  or die "the workers did not exit";
	$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION $sub ENABLE");
}

$node_publisher->safe_psql('postgres', q{
	CREATE TABLE tab_first (a int PRIMARY KEY, b text);
	CREATE TABLE tab_sync (a int PRIMARY KEY, b text);
	INSERT INTO tab_sync VALUES (1, 'hold');
	INSERT INTO tab_sync SELECT g, 'copied' FROM generate_series(2, 10) g;
	CREATE PUBLICATION tap_pub_resume FOR TABLE tab_first;
});

# ENABLE ALWAYS because the workers run with session_replication_role =
# replica, and an empty search_path, hence public.tab_gate.  The wait is
# bounded so a failed run cannot hold a worker forever.
$node_subscriber->safe_psql('postgres', q{
	CREATE TABLE tab_first (a int PRIMARY KEY, b text);
	CREATE TABLE tab_sync (a int, b text);
	CREATE TABLE tab_gate (name text PRIMARY KEY);
	CREATE FUNCTION tab_hold() RETURNS trigger LANGUAGE plpgsql AS $$
	BEGIN
		FOR i IN 1..1200 LOOP
			EXIT WHEN EXISTS (SELECT 1 FROM public.tab_gate WHERE name = TG_ARGV[0]);
			PERFORM pg_sleep(0.1);
		END LOOP;
		RETURN NEW;
	END $$;
	CREATE TRIGGER hold_apply BEFORE INSERT ON tab_first
		FOR EACH ROW WHEN (NEW.b = 'hold') EXECUTE FUNCTION tab_hold('apply');
	ALTER TABLE tab_first ENABLE ALWAYS TRIGGER hold_apply;
	CREATE TRIGGER hold_copy BEFORE INSERT ON tab_sync
		FOR EACH ROW WHEN (NEW.b = 'hold') EXECUTE FUNCTION tab_hold('copy');
	ALTER TABLE tab_sync ENABLE ALWAYS TRIGGER hold_copy;
});

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr' "
	  . "PUBLICATION tap_pub_resume");
$node_subscriber->poll_query_until('postgres',
	"SELECT srsubstate = 'r' FROM pg_subscription_rel "
	  . "WHERE srrelid = 'tab_first'::regclass")
  or die "tab_first did not become ready";

# The apply worker stops inside its first transaction, so it has no progress
# to restart from, and the transaction after it stays pending.  That one is
# committed before tab_sync is copied.
$node_publisher->safe_psql('postgres',
	"ALTER PUBLICATION tap_pub_resume ADD TABLE tab_sync");
$node_publisher->safe_psql('postgres', "INSERT INTO tab_first VALUES (1, 'hold')");
wait_until(sub { held('apply') }, $PostgreSQL::Test::Utils::timeout_default)
  or die "the apply worker did not reach the held row";
$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_sync VALUES (11, 'before the copy')");
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION $sub REFRESH PUBLICATION");

my $relid = $node_subscriber->safe_psql('postgres',
	"SELECT 'tab_sync'::regclass::oid");
my $relstate = "SELECT srsubstate FROM pg_subscription_rel WHERE srrelid = $relid";

# Only the apply worker starts the copy, and it is held: restart it until it
# starts the tablesync worker before it is held again.
my $copying = 0;
foreach (1 .. 10)
{
	restart_subscription();
	last if $copying = wait_until(sub { held('tablesync') }, 20);
}
die "the copy never started" unless $copying;
wait_until(sub { held('apply') }, $PostgreSQL::Test::Utils::timeout_default)
  or die "the apply worker was not held again";

# With the apply worker held, nothing answers the tablesync worker once its
# copy is done, so the table stays in FINISHEDCOPY.
$node_subscriber->safe_psql('postgres', "INSERT INTO tab_gate VALUES ('copy')");
$node_subscriber->poll_query_until('postgres', "SELECT srsubstate = 'f' FROM ($relstate) s")
  or die "the copy did not finish";
is( $node_subscriber->safe_psql('postgres',
		"SELECT count(*) FROM tab_sync WHERE a = 11"),
	'1', 'the copy holds the row committed before it');

# Restart until the apply worker answers the resumed tablesync worker before it
# is held again.  The answer can arrive just before the hold, hence the last
# look at the state.
my $state = 'f';
foreach (1 .. 10)
{
	restart_subscription();
	wait_until(
		sub {
			$state = $node_subscriber->safe_psql('postgres', $relstate);
			return $state =~ /^[sr]$/ || held('apply');
		},
		30);
	wait_until(
		sub {
			$state = $node_subscriber->safe_psql('postgres', $relstate);
			return $state =~ /^[sr]$/;
		},
		3);
	last if $state =~ /^[sr]$/;
}
like($state, qr/^[sr]$/, 'the resumed tablesync worker finished the sync');

$node_subscriber->safe_psql('postgres', "INSERT INTO tab_gate VALUES ('apply')");
$node_publisher->safe_psql('postgres', "INSERT INTO tab_first VALUES (2, 'after')");
$node_subscriber->poll_query_until('postgres', "SELECT count(*) = 2 FROM tab_first")
  or die "the apply worker did not catch up";

TODO:
{
	# The resumed tablesync worker starts from 0 instead of its copy's
	# snapshot, and so does an apply worker with no progress, so the table
	# is synchronized at 0 and the apply worker applies everything it is sent.
	local $TODO = 'a tablesync worker resumed from FINISHEDCOPY forgets the snapshot of its copy';
	is( $node_subscriber->safe_psql('postgres',
			"SELECT count(*) FROM tab_sync WHERE a = 11"),
		'1', 'the row the copy already holds was not applied again');
}

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");

done_testing();
