# Copyright (c) YugabyteDB, Inc.

# Against a YugabyteDB publisher that allows LSN types, the subscriber creates
# HYBRID_TIME slots, for the subscription and for each table sync.  An LSN is
# then a commit hybrid time, which means the same on every slot.
#
# The subscriber's tables have no primary key, so a transaction applied twice
# shows as duplicate rows rather than as a duplicate-key error.  Covered:
# - the type of both slots;
# - the table sync hand-off, with commits during the copy that the apply
#   worker leaves to the tablesync worker;
# - the units of what the subscriber confirms;
# - a transaction the apply worker has received part of: every record of it
#   carries its commit LSN, so confirming one would confirm the transaction;
# - an apply worker killed with no feedback ever sent, so the publisher
#   resends everything.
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

if (!($node_publisher->can('is_yb') && $node_publisher->is_yb))
{
	plan skip_all => 'slot LSN types exist only on a YugabyteDB publisher';
}
if ($node_publisher->safe_psql('postgres',
		"SELECT coalesce(current_setting('yb_allow_replication_slot_lsn_types', true), '')")
	ne 'on')
{
	plan skip_all => 'the publisher does not allow slot LSN types';
}
if ($node_subscriber->safe_psql('postgres',
		"SELECT coalesce(current_setting('yb_test_subscription_skip_feedback', true), 'missing')")
	eq 'missing')
{
	plan skip_all => 'subscriber was not built with yb_test_subscription_skip_feedback';
}

my $sub = 'tap_sub_ht';

sub slot_type
{
	my ($slot) = @_;
	return $node_publisher->safe_psql('postgres',
		"SELECT yb_lsn_type FROM pg_replication_slots WHERE slot_name = '$slot'");
}

sub confirmed_flush
{
	return $node_publisher->safe_psql('postgres',
		"SELECT confirmed_flush_lsn - '0/0' FROM pg_replication_slots "
		  . "WHERE slot_name = '$sub'");
}

# Rows, distinct keys and the largest key: equal counts mean nothing was
# applied twice, and the count and largest key mean nothing was lost.
sub contents
{
	my ($table) = @_;
	return $node_subscriber->safe_psql('postgres',
		"SELECT count(*) || '/' || count(DISTINCT a) || '/' || coalesce(max(a), 0) FROM $table");
}

sub worker_pid
{
	return $node_subscriber->safe_psql('postgres',
		"SELECT pid FROM pg_stat_subscription "
		  . "WHERE subname = '$sub' AND relid IS NULL AND pid IS NOT NULL");
}

sub restart_worker
{
	$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION $sub DISABLE");
	$node_subscriber->poll_query_until('postgres',
		"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = '$sub' AND pid IS NOT NULL")
	  or die "the apply worker did not exit";
	$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION $sub ENABLE");
	$node_subscriber->poll_query_until('postgres',
		"SELECT count(*) = 1 FROM pg_stat_subscription "
		  . "WHERE subname = '$sub' AND relid IS NULL AND pid IS NOT NULL")
	  or die "the apply worker did not start";
}

sub insert_rows
{
	my ($from, $to) = @_;
	$node_publisher->safe_psql('postgres',
		join("\n", map { "INSERT INTO tab_ht VALUES ($_, 'r$_');" } $from .. $to));
}

$node_publisher->safe_psql('postgres', q{
	CREATE TABLE tab_marker (a int PRIMARY KEY);
	CREATE TABLE tab_ht (a int PRIMARY KEY, b text);
	CREATE TABLE tab_big (a int PRIMARY KEY);
	INSERT INTO tab_ht SELECT g, 'copied' FROM generate_series(1, 10) g;
	CREATE PUBLICATION tap_pub_ht FOR TABLE tab_marker, tab_ht, tab_big;
});

# The trigger holds the copy open, as in 205.  ENABLE ALWAYS because the
# worker runs with session_replication_role = replica.
$node_subscriber->safe_psql('postgres', q{
	CREATE TABLE tab_marker (a int);
	CREATE TABLE tab_ht (a int, b text);
	CREATE TABLE tab_big (a int);
	CREATE TABLE tab_gate (open bool);
	CREATE FUNCTION tab_hold() RETURNS trigger LANGUAGE plpgsql AS $$
	BEGIN
		FOR i IN 1..1200 LOOP
			EXIT WHEN EXISTS (SELECT 1 FROM public.tab_gate);
			PERFORM pg_sleep(0.1);
		END LOOP;
		RETURN NEW;
	END $$;
	CREATE TRIGGER tab_ht_hold BEFORE INSERT ON tab_ht
		FOR EACH ROW WHEN (NEW.a = 1) EXECUTE FUNCTION tab_hold();
	ALTER TABLE tab_ht ENABLE ALWAYS TRIGGER tab_ht_hold;
	CREATE TRIGGER tab_big_hold BEFORE INSERT ON tab_big
		FOR EACH ROW WHEN (NEW.a = 99990) EXECUTE FUNCTION tab_hold();
	ALTER TABLE tab_big ENABLE ALWAYS TRIGGER tab_big_hold;
});

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr' PUBLICATION tap_pub_ht");

# Held in the trigger, the tablesync worker has read the first row: its
# snapshot is taken, and later commits are left to its catch-up.
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 1 FROM pg_stat_activity "
	  . "WHERE backend_type = 'logical replication tablesync worker' AND wait_event = 'PgSleep'")
  or die "the tablesync worker never reached the trigger";

is(slot_type($sub), 'HYBRID_TIME', 'the subscription slot is HYBRID_TIME');
is( $node_publisher->safe_psql('postgres',
		"SELECT string_agg(DISTINCT yb_lsn_type, ',') FROM pg_replication_slots "
		  . "WHERE slot_name LIKE 'pg\\_%\\_sync\\_%'"),
	'HYBRID_TIME', 'the tablesync slot is HYBRID_TIME');

# Commits during the copy, and a later one to another table that the apply
# worker applies, so it moves past the ones it leaves to table sync.
insert_rows(11, 20);
$node_publisher->safe_psql('postgres', 'INSERT INTO tab_marker VALUES (1)');
$node_subscriber->poll_query_until('postgres', 'SELECT count(*) = 1 FROM tab_marker')
  or die "the apply worker did not apply past the copy's snapshot";

$node_subscriber->safe_psql('postgres', 'INSERT INTO tab_gate VALUES (true)');
$node_subscriber->wait_for_subscription_sync($node_publisher, $sub);
$node_publisher->wait_for_catchup($sub);
is(contents('tab_ht'), '20/20/20',
	'the copy and the commits during it are applied once each');

insert_rows(21, 25);
$node_publisher->wait_for_catchup($sub);
is(contents('tab_ht'), '25/25/25', 'streaming after the sync applies once');

# A hybrid time is far above 2^40; a SEQUENCE slot's counter is not.
ok( $node_publisher->poll_query_until('postgres',
		"SELECT confirmed_flush_lsn - '0/0' > 2^40 FROM pg_replication_slots "
		  . "WHERE slot_name = '$sub'"),
	'the subscriber confirms hybrid-time positions');

# A transaction large enough to reach the subscriber over many reads.  Between
# them the worker sends feedback; held near the end, it has committed nothing
# of it.  The publisher must not hear it confirmed, or a restart would not
# resend it.
$node_publisher->safe_psql('postgres', 'INSERT INTO tab_marker VALUES (2)');
$node_publisher->wait_for_catchup($sub);
$node_subscriber->safe_psql('postgres', 'DELETE FROM tab_gate');
my $flush_before = confirmed_flush();
$node_publisher->safe_psql('postgres',
	'INSERT INTO tab_big SELECT g FROM generate_series(1, 100000) g');
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 1 FROM pg_stat_activity "
	  . "WHERE backend_type = 'logical replication apply worker' AND wait_event = 'PgSleep'")
  or die "the apply worker never reached the trigger";
# Feedback goes out whenever the worker has read all that has arrived, and the
# transaction arrived over many reads.  The wait is for that feedback to be
# processed; it stays below wal_sender_timeout, which would end the stream.
sleep(3);
is(confirmed_flush(), $flush_before,
	'nothing of a transaction being received is confirmed');

my $pid = worker_pid();
$node_subscriber->safe_psql('postgres', "SELECT pg_terminate_backend($pid)");
$node_subscriber->safe_psql('postgres', 'INSERT INTO tab_gate VALUES (true)');
$node_publisher->wait_for_catchup($sub);
is( $node_subscriber->safe_psql('postgres',
		'SELECT count(*) || \'/\' || count(DISTINCT a) FROM tab_big'),
	'100000/100000', 'the transaction is resent after the kill and applied once');

# No feedback from here on: after a kill the publisher resends everything since
# the confirmed position, and the worker resumes past what it applied.
$node_subscriber->safe_psql('postgres',
	"ALTER DATABASE postgres SET yb_test_subscription_skip_feedback = on");
restart_worker();
$flush_before = confirmed_flush();
insert_rows(26, 35);
$node_publisher->wait_for_catchup($sub);
is(confirmed_flush(), $flush_before, 'no feedback reached the publisher');

$pid = worker_pid();
$node_subscriber->safe_psql('postgres', "SELECT pg_terminate_backend($pid)");
insert_rows(36, 40);
$node_publisher->wait_for_catchup($sub);
is(contents('tab_ht'), '40/40/40',
	'after a kill, resent transactions are not applied again');

restart_worker();
insert_rows(41, 45);
$node_publisher->wait_for_catchup($sub);
is(contents('tab_ht'), '45/45/45', 'nor after a second restart');

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");
$node_subscriber->safe_psql('postgres',
	"ALTER DATABASE postgres RESET yb_test_subscription_skip_feedback");

done_testing();
