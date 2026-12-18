# Copyright (c) YugabyteDB, Inc.

# A replicated TRUNCATE is a DDL on a YugabyteDB subscriber, and it joins the
# apply transaction: it applies atomically with the DML around it, and an error
# later in the transaction rolls it back with the DML.  Only a PostgreSQL
# publisher sends TRUNCATE.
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

if ($node_publisher->can('is_yb') && $node_publisher->is_yb)
{
	plan skip_all => 'a YugabyteDB publisher does not send TRUNCATE (#29674)';
}

my $sub = 'tap_sub_truncate_atomic';
for my $node ($node_publisher, $node_subscriber)
{
	$node->safe_psql('postgres', q{
		CREATE TABLE tab_t (a int PRIMARY KEY);
		CREATE TABLE tab_o (a int PRIMARY KEY);
	});
}
$node_publisher->safe_psql('postgres', q{
	INSERT INTO tab_t VALUES (1), (2), (3);
	CREATE PUBLICATION tap_pub_truncate_atomic FOR TABLE tab_t, tab_o;
});

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
$node_subscriber->safe_psql('postgres', qq{
	CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_truncate_atomic;
});
$node_subscriber->wait_for_subscription_sync($node_publisher, $sub);

sub contents
{
	my ($table) = @_;
	return $node_subscriber->safe_psql('postgres',
		"SELECT coalesce(string_agg(a::text, ',' ORDER BY a), '') FROM $table");
}

is(contents('tab_t'), '1,2,3', 'initial copy');

# DML on both sides of the TRUNCATE, in one transaction.
$node_publisher->safe_psql('postgres', q{
	BEGIN;
	INSERT INTO tab_t VALUES (4);
	INSERT INTO tab_o VALUES (10);
	TRUNCATE tab_t, tab_o;
	INSERT INTO tab_t VALUES (5);
	INSERT INTO tab_o VALUES (11);
	COMMIT;
});
$node_publisher->wait_for_catchup($sub);
is(contents('tab_t'), '5', 'TRUNCATE applied with the DML before and after it');
is(contents('tab_o'), '11', 'TRUNCATE of a second table in the same command');

# A row only the subscriber has makes the last INSERT fail, after the TRUNCATE.
# Until it is removed, every retry must roll the TRUNCATE back with the rest.
$node_subscriber->safe_psql('postgres', 'INSERT INTO tab_o VALUES (100)');
$node_publisher->safe_psql('postgres', q{
	BEGIN;
	INSERT INTO tab_t VALUES (6);
	TRUNCATE tab_t;
	INSERT INTO tab_t VALUES (7);
	INSERT INTO tab_o VALUES (100);
	COMMIT;
});
ok( $node_subscriber->poll_query_until('postgres', qq{
		SELECT apply_error_count > 0 FROM pg_stat_subscription_stats
		WHERE subname = '$sub'}),
	'the apply fails on the duplicate key');
is(contents('tab_t'), '5', 'the failed transaction left tab_t as it was');
is(contents('tab_o'), '11,100', 'the failed transaction left tab_o as it was');

$node_subscriber->safe_psql('postgres', 'DELETE FROM tab_o WHERE a = 100');
$node_publisher->wait_for_catchup($sub);
is(contents('tab_t'), '7', 'the retried transaction applied the TRUNCATE');
is(contents('tab_o'), '11,100', 'the retried transaction applied its INSERT');

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");

done_testing();
