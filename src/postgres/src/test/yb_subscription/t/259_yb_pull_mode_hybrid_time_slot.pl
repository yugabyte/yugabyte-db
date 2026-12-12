# Copyright (c) YugabyteDB, Inc.

# Pull mode (yb_subscription_pull_mode) on the HYBRID_TIME slot the subscriber
# creates.  Every row a peek returns for one transaction carries its commit
# LSN, and the worker confirms with pg_logical_slot_get_binary_changes up to
# the end of what it committed, which on this slot is a hybrid time.
#
# The subscriber's table has no primary key, so a transaction applied twice
# shows as duplicate rows.  Covered: what is confirmed, a kill with confirmation
# withheld, and SET (slot_name) to another HYBRID_TIME slot.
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
	plan skip_all => 'pull mode needs a YugabyteDB publisher';
}
if ($node_publisher->safe_psql('postgres',
		"SELECT coalesce(current_setting('yb_allow_replication_slot_lsn_types', true), '')")
	ne 'on')
{
	plan skip_all => 'the publisher does not allow slot LSN types';
}
if ($node_subscriber->safe_psql('postgres',
		"SELECT coalesce(current_setting('yb_subscription_pull_mode', true), 'missing')")
	eq 'missing')
{
	plan skip_all => 'subscriber was not built with yb_subscription_pull_mode';
}

$node_publisher->append_conf('postgresql.conf',
	'yb_enable_replication_slot_query_api = on');
$node_publisher->reload;
$node_subscriber->append_conf('postgresql.conf', q{
yb_subscription_pull_mode = on
yb_subscription_pull_interval_ms = 200
});
$node_subscriber->reload;

my $plugin = $node_subscriber->safe_psql('postgres',
	"SELECT CASE WHEN current_setting('yb_subscription_use_yboutput', true) = 'on' "
	  . "THEN 'yboutput' ELSE 'pgoutput' END");

my $sub = 'tap_sub_pull_ht';

sub confirmed_flush
{
	my ($slot) = @_;
	return $node_publisher->safe_psql('postgres',
		"SELECT confirmed_flush_lsn - '0/0' FROM pg_replication_slots WHERE slot_name = '$slot'");
}

sub contents
{
	return $node_subscriber->safe_psql('postgres',
		"SELECT count(*) || '/' || count(DISTINCT a) || '/' || coalesce(max(a), 0) FROM tab_pull_ht");
}

sub insert_rows
{
	my ($from, $to) = @_;
	$node_publisher->safe_psql('postgres',
		join("\n", map { "INSERT INTO tab_pull_ht VALUES ($_);" } $from .. $to));
}

sub disable
{
	$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION $sub DISABLE");
	$node_subscriber->poll_query_until('postgres',
		"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = '$sub' AND pid IS NOT NULL")
	  or die "the apply worker did not exit";
}

sub enable
{
	$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION $sub ENABLE");
	$node_subscriber->poll_query_until('postgres',
		"SELECT count(*) = 1 FROM pg_stat_subscription "
		  . "WHERE subname = '$sub' AND relid IS NULL AND pid IS NOT NULL")
	  or die "the apply worker did not start";
}

$node_publisher->safe_psql('postgres', q{
	CREATE TABLE tab_pull_ht (a int PRIMARY KEY);
	INSERT INTO tab_pull_ht SELECT generate_series(1, 5);
	CREATE PUBLICATION tap_pub_pull_ht FOR TABLE tab_pull_ht;
});
$node_subscriber->safe_psql('postgres', 'CREATE TABLE tab_pull_ht (a int)');

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr' PUBLICATION tap_pub_pull_ht");
$node_subscriber->wait_for_subscription_sync($node_publisher, $sub);
is( $node_publisher->safe_psql('postgres',
		"SELECT yb_lsn_type FROM pg_replication_slots WHERE slot_name = '$sub'"),
	'HYBRID_TIME', 'the slot is HYBRID_TIME');

# Several rows per transaction, so one transaction's rows share an LSN.
$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_pull_ht SELECT generate_series(6, 20)");
insert_rows(21, 25);
$node_publisher->wait_for_catchup($sub);
is(contents(), '25/25/25', 'applied once');
ok( $node_publisher->poll_query_until('postgres',
		"SELECT confirmed_flush_lsn - '0/0' > 2^40 FROM pg_replication_slots "
		  . "WHERE slot_name = '$sub'"),
	'the confirmed position is a hybrid time');

# With confirmation withheld, every poll returns everything since the last
# confirmed position, and so does the first poll after a kill.
$node_subscriber->safe_psql('postgres',
	"ALTER DATABASE postgres SET yb_test_subscription_skip_feedback = on");
disable();
enable();
my $flush_before = confirmed_flush($sub);
insert_rows(26, 30);
$node_publisher->wait_for_catchup($sub);
is(confirmed_flush($sub), $flush_before, 'nothing is confirmed while feedback is withheld');
my $pid = $node_subscriber->safe_psql('postgres',
	"SELECT pid FROM pg_stat_subscription WHERE subname = '$sub' AND relid IS NULL");
$node_subscriber->safe_psql('postgres', "SELECT pg_terminate_backend($pid)");
insert_rows(31, 35);
$node_publisher->wait_for_catchup($sub);
is(contents(), '35/35/35', 'after a kill, what is returned again is not applied again');
$node_subscriber->safe_psql('postgres',
	"ALTER DATABASE postgres RESET yb_test_subscription_skip_feedback");

# A peek takes no start position, so the new slot returns 36 to 40 again and
# they are skipped on BEGIN.
$node_publisher->safe_psql('postgres',
	"SELECT 1 FROM pg_create_logical_replication_slot("
	  . "'tap_pull_ht2', '$plugin', false, false, false, 'HYBRID_TIME')");
insert_rows(36, 40);
$node_publisher->wait_for_catchup($sub);
disable();
insert_rows(41, 45);
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION $sub SET (slot_name = 'tap_pull_ht2')");
enable();
$node_publisher->wait_for_catchup($sub);
is(contents(), '45/45/45', 'SET (slot_name) to another HYBRID_TIME slot');
ok( $node_publisher->poll_query_until('postgres',
		"SELECT confirmed_flush_lsn - '0/0' > $flush_before FROM pg_replication_slots "
		  . "WHERE slot_name = 'tap_pull_ht2'"),
	'the new slot is confirmed past the old one\'s position');
$node_publisher->safe_psql('postgres', "SELECT pg_drop_replication_slot('$sub')");

disable();
$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");

done_testing();
