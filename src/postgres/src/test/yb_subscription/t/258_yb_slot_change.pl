# Copyright (c) YugabyteDB, Inc.

# The subscription progress row outlives the slot it was recorded against: it
# survives ALTER SUBSCRIPTION ... SET (slot_name) and a slot dropped and
# recreated under the same name.  The apply worker resumes the new slot from
# the row only when the slot is HYBRID_TIME, whose LSNs are commit hybrid times
# on every slot.  A SEQUENCE slot numbers its own LSNs, so it starts from its
# confirmed position, and what it resends is skipped on BEGIN.
#
# Each step changes the slot while transactions are in flight, and the
# subscriber's tables have no primary key, so a transaction applied twice
# shows as duplicate rows and one dropped shows as a missing key.  Covered:
# - SET (slot_name) to a HYBRID_TIME slot created before some transactions
#   applied through the old one;
# - a HYBRID_TIME slot dropped and recreated under the same name;
# - SET (slot_name) from HYBRID_TIME to SEQUENCE, then SEQUENCE to SEQUENCE;
# - a SEQUENCE slot's apply worker killed with no feedback sent;
# - CREATE SUBSCRIPTION with create_slot = false, for a slot of each type.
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

# Slots made here decode with the plugin the subscriber would have used.
my $plugin = $node_subscriber->safe_psql('postgres',
	"SELECT CASE WHEN current_setting('yb_subscription_use_yboutput', true) = 'on' "
	  . "THEN 'yboutput' ELSE 'pgoutput' END");

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
my $sub = 'tap_sub_sc';

sub create_slot
{
	my ($slot, $type) = @_;
	$node_publisher->safe_psql('postgres',
		"SELECT slot_name FROM pg_create_logical_replication_slot("
		  . "'$slot', '$plugin', false, false, false, '$type')");
}

sub drop_slot
{
	my ($slot) = @_;
	$node_publisher->poll_query_until('postgres',
		"SELECT NOT active FROM pg_replication_slots WHERE slot_name = '$slot'")
	  or die "slot $slot stayed active";
	$node_publisher->safe_psql('postgres', "SELECT pg_drop_replication_slot('$slot')");
}

sub slot_type
{
	my ($slot) = @_;
	return $node_publisher->safe_psql('postgres',
		"SELECT yb_lsn_type FROM pg_replication_slots WHERE slot_name = '$slot'");
}

sub insert_rows
{
	my ($table, $from, $to) = @_;
	$node_publisher->safe_psql('postgres',
		join("\n", map { "INSERT INTO $table VALUES ($_);" } $from .. $to));
}

# Rows / distinct keys / largest key.
sub contents
{
	my ($table) = @_;
	return $node_subscriber->safe_psql('postgres',
		"SELECT count(*) || '/' || count(DISTINCT a) || '/' || coalesce(max(a), 0) FROM $table");
}

sub disable
{
	my ($name) = @_;
	$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION $name DISABLE");
	$node_subscriber->poll_query_until('postgres',
		"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = '$name' AND pid IS NOT NULL")
	  or die "the apply worker of $name did not exit";
}

sub enable
{
	my ($name) = @_;
	$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION $name ENABLE");
	$node_subscriber->poll_query_until('postgres',
		"SELECT count(*) = 1 FROM pg_stat_subscription "
		  . "WHERE subname = '$name' AND relid IS NULL AND pid IS NOT NULL")
	  or die "the apply worker of $name did not start";
}

sub switch_slot
{
	my ($slot) = @_;
	$node_subscriber->safe_psql('postgres',
		"ALTER SUBSCRIPTION $sub SET (slot_name = '$slot')");
}

for my $t ('tab_sc', 'tab_cs_seq', 'tab_cs_ht')
{
	$node_publisher->safe_psql('postgres', "CREATE TABLE $t (a int PRIMARY KEY)");
	$node_subscriber->safe_psql('postgres', "CREATE TABLE $t (a int)");
	$node_publisher->safe_psql('postgres', "CREATE PUBLICATION pub_$t FOR TABLE $t");
}

$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr' "
	  . "PUBLICATION pub_tab_sc WITH (copy_data = false)");
is(slot_type($sub), 'HYBRID_TIME', 'CREATE SUBSCRIPTION creates a HYBRID_TIME slot');

insert_rows('tab_sc', 1, 5);
$node_publisher->wait_for_catchup($sub);

# 6 to 10 reach both slots and are applied through the old one; 11 to 15 only
# through the new one.  Resumed from the old slot's position, the new slot
# filters 6 to 10 and sends 11 to 15.
create_slot('tap_sc_ht', 'HYBRID_TIME');
insert_rows('tab_sc', 6, 10);
$node_publisher->wait_for_catchup($sub);
disable($sub);
insert_rows('tab_sc', 11, 15);
switch_slot('tap_sc_ht');
enable($sub);
$node_publisher->wait_for_catchup($sub);
is(contents('tab_sc'), '15/15/15', 'SET (slot_name) to a HYBRID_TIME slot');
drop_slot($sub);

# The progress row is past every transaction of the recreated slot, so a
# SEQUENCE slot here would be started past its first transactions.
disable($sub);
drop_slot('tap_sc_ht');
create_slot('tap_sc_ht', 'HYBRID_TIME');
insert_rows('tab_sc', 16, 20);
enable($sub);
$node_publisher->wait_for_catchup($sub);
is(contents('tab_sc'), '20/20/20', 'a HYBRID_TIME slot recreated under the same name');

# The progress row now holds a hybrid time, which a SEQUENCE slot's counters
# never reach: started there, it would send nothing.
my $log_offset = -s $node_subscriber->logfile;
create_slot('tap_sc_seq1', 'SEQUENCE');
insert_rows('tab_sc', 21, 25);
$node_publisher->wait_for_catchup($sub);
disable($sub);
insert_rows('tab_sc', 26, 30);
switch_slot('tap_sc_seq1');
enable($sub);
$node_publisher->wait_for_catchup($sub);
is(contents('tab_sc'), '30/30/30', 'SET (slot_name) from HYBRID_TIME to SEQUENCE');
ok( $node_subscriber->log_content($log_offset) =~
	  /replication slot "tap_sc_seq1" has SEQUENCE LSNs; resuming from its confirmed position/,
	'a SEQUENCE slot resumes from its own confirmed position');
drop_slot('tap_sc_ht');

# With no feedback, the SEQUENCE slot resends everything after a kill.
$node_subscriber->safe_psql('postgres',
	"ALTER DATABASE postgres SET yb_test_subscription_skip_feedback = on");
disable($sub);
enable($sub);
insert_rows('tab_sc', 31, 35);
$node_publisher->wait_for_catchup($sub);
my $pid = $node_subscriber->safe_psql('postgres',
	"SELECT pid FROM pg_stat_subscription WHERE subname = '$sub' AND relid IS NULL");
$node_subscriber->safe_psql('postgres', "SELECT pg_terminate_backend($pid)");
insert_rows('tab_sc', 36, 40);
$node_publisher->wait_for_catchup($sub);
is(contents('tab_sc'), '40/40/40', 'a SEQUENCE slot resent everything after a kill');

# The case HYBRID_TIME slots exist for: the old slot's counter is no position
# on the new one.
create_slot('tap_sc_seq2', 'SEQUENCE');
insert_rows('tab_sc', 41, 45);
$node_publisher->wait_for_catchup($sub);
disable($sub);
insert_rows('tab_sc', 46, 50);
switch_slot('tap_sc_seq2');
enable($sub);
$node_publisher->wait_for_catchup($sub);
is(contents('tab_sc'), '50/50/50', 'SET (slot_name) from SEQUENCE to SEQUENCE');
drop_slot('tap_sc_seq1');

$node_subscriber->safe_psql('postgres',
	"ALTER DATABASE postgres RESET yb_test_subscription_skip_feedback");
disable($sub);
$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");

# create_slot = false keeps the user's slot as it is.  The copy's own slot is
# still the subscriber's to create.
for my $type ('SEQUENCE', 'HYBRID_TIME')
{
	my $table = $type eq 'SEQUENCE' ? 'tab_cs_seq' : 'tab_cs_ht';
	my $name  = "tap_sub_cs_" . lc(substr($type, 0, 3));

	insert_rows($table, 1, 5);
	create_slot($name, $type);
	$node_subscriber->safe_psql('postgres',
		"CREATE SUBSCRIPTION $name CONNECTION '$publisher_connstr' "
		  . "PUBLICATION pub_$table WITH (create_slot = false, slot_name = '$name')");
	$node_subscriber->wait_for_subscription_sync($node_publisher, $name);
	insert_rows($table, 6, 10);
	$node_publisher->wait_for_catchup($name);
	is(contents($table), '10/10/10', "create_slot = false with a $type slot");

	disable($name);
	insert_rows($table, 11, 15);
	enable($name);
	$node_publisher->wait_for_catchup($name);
	is(contents($table), '15/15/15', "and across a restart");
	is(slot_type($name), $type, "the $type slot keeps its type");

	disable($name);
	$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $name");
}

done_testing();
