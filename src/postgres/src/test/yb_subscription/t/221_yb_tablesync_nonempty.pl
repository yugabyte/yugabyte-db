# Copyright (c) YugabyteDB, Inc.

# The initial copy is refused for a table that already holds rows.
#
# A failed copy is cleaned up by emptying the table, so the copy may only start
# on a table with nothing of the user's in it.  CREATE SUBSCRIPTION and
# ALTER SUBSCRIPTION ... REFRESH PUBLICATION report it in the session; the
# tablesync worker checks again, since rows can appear after that.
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
	CREATE TABLE tab_ne1 (a int PRIMARY KEY, b text);
	CREATE TABLE tab_ne2 (a int PRIMARY KEY, b text);
	INSERT INTO tab_ne1 VALUES (1, 'pub'), (2, 'pub');
	INSERT INTO tab_ne2 VALUES (1, 'pub'), (2, 'pub');
	CREATE PUBLICATION tap_pub_ne FOR TABLE tab_ne1;
});
$node_subscriber->safe_psql('postgres', q{
	CREATE TABLE tab_ne1 (a int PRIMARY KEY, b text);
	CREATE TABLE tab_ne2 (a int PRIMARY KEY, b text);
	INSERT INTO tab_ne1 VALUES (10, 'sub');
});

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
my ($ret, $stdout, $stderr);

# CREATE SUBSCRIPTION
($ret, $stdout, $stderr) = $node_subscriber->psql('postgres', qq{
	CREATE SUBSCRIPTION tap_sub_ne CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_ne;
});
like($stderr,
	qr/cannot copy initial data into table "public.tab_ne1" because it is not empty/,
	'CREATE SUBSCRIPTION refuses a table that holds rows');
is($node_subscriber->safe_psql('postgres',
		"SELECT count(*) FROM pg_subscription WHERE subname = 'tap_sub_ne'"),
	'0', 'and creates nothing');
is($node_publisher->safe_psql('postgres',
		"SELECT count(*) FROM pg_replication_slots WHERE slot_name = 'tap_sub_ne'"),
	'0', 'not even the slot');

# The worker's own check: the row arrives after the subscription exists.
$node_subscriber->safe_psql('postgres', "TRUNCATE tab_ne1");
$node_subscriber->safe_psql('postgres', qq{
	CREATE SUBSCRIPTION tap_sub_ne CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_ne WITH (enabled = false);
});
$node_subscriber->safe_psql('postgres', "INSERT INTO tab_ne1 VALUES (10, 'sub')");
$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION tap_sub_ne ENABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT sync_table_error_count > 0 FROM pg_stat_subscription_stats WHERE subname = 'tap_sub_ne'")
  or die "the tablesync worker did not fail";
is($node_subscriber->safe_psql('postgres',
		"SELECT srsubstate FROM pg_subscription_rel WHERE srrelid = 'tab_ne1'::regclass"),
	'i', 'the tablesync worker refuses the table before it starts copying');
is($node_subscriber->safe_psql('postgres',
		"SELECT string_agg(a || '/' || b, ',' ORDER BY a) FROM tab_ne1"),
	'10/sub', 'and leaves its rows alone');

$node_subscriber->safe_psql('postgres', "DELETE FROM tab_ne1");
ok( $node_subscriber->poll_query_until('postgres',
		"SELECT count(*) = 0 FROM pg_subscription_rel WHERE srsubstate NOT IN ('r', 's')"),
	'the table syncs once it is empty');
is($node_subscriber->safe_psql('postgres',
		"SELECT string_agg(a || '/' || b, ',' ORDER BY a) FROM tab_ne1"),
	'1/pub,2/pub', 'with the publisher rows');

# REFRESH PUBLICATION
$node_publisher->safe_psql('postgres',
	"ALTER PUBLICATION tap_pub_ne ADD TABLE tab_ne2");
$node_subscriber->safe_psql('postgres', "INSERT INTO tab_ne2 VALUES (10, 'sub')");
($ret, $stdout, $stderr) = $node_subscriber->psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_ne REFRESH PUBLICATION");
like($stderr,
	qr/cannot copy initial data into table "public.tab_ne2" because it is not empty/,
	'REFRESH PUBLICATION refuses a table that holds rows');
is($node_subscriber->safe_psql('postgres',
		"SELECT count(*) FROM pg_subscription_rel WHERE srrelid = 'tab_ne2'::regclass"),
	'0', 'and does not add it');

# Without a copy there is nothing to clean up, so rows are fine.
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_ne REFRESH PUBLICATION WITH (copy_data = false)");
is($node_subscriber->safe_psql('postgres',
		"SELECT srsubstate FROM pg_subscription_rel WHERE srrelid = 'tab_ne2'::regclass"),
	'r', 'copy_data = false accepts it');
$node_publisher->safe_psql('postgres', "INSERT INTO tab_ne2 VALUES (3, 'pub')");
ok( $node_subscriber->poll_query_until('postgres',
		"SELECT string_agg(a || '/' || b, ',' ORDER BY a) = '3/pub,10/sub' FROM tab_ne2"),
	'and replicates changes into it');

$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION tap_sub_ne DISABLE");
$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub_ne");

done_testing();
