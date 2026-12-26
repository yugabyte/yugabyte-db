# Copyright (c) YugabyteDB, Inc.

# A subscription's replication origin outlives the slot it streams from: its
# progress survives ALTER SUBSCRIPTION ... SET (slot_name) and a slot dropped
# and recreated under the same name.  On a HYBRID_TIME slot an LSN is a commit
# hybrid time, the same on every slot, so the apply worker resumes the new slot
# from the origin's progress, and the walsender filters what was applied
# through the old one.
#
# Each step changes the slot while transactions are in flight, and the
# subscriber's tables have no primary key, so a transaction applied twice
# shows as duplicate rows and one dropped shows as a missing key.  Covered:
# - SET (slot_name) to a HYBRID_TIME slot created before some transactions
#   applied through the old one;
# - a HYBRID_TIME slot dropped and recreated under the same name.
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
	plan skip_all => 'HYBRID_TIME slots exist only on a YugabyteDB publisher';
}
# A subscriber creates yboutput slots on a YugabyteDB publisher; do the same.
my $plugin = 'yboutput';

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

for my $t ('tab_sc')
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

# The origin's progress is past the recreated slot's start, which is a hybrid
# time like any other.
disable($sub);
drop_slot('tap_sc_ht');
create_slot('tap_sc_ht', 'HYBRID_TIME');
insert_rows('tab_sc', 16, 20);
enable($sub);
$node_publisher->wait_for_catchup($sub);
is(contents('tab_sc'), '20/20/20', 'a HYBRID_TIME slot recreated under the same name');

disable($sub);
$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");

done_testing();
