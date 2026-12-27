# Copyright (c) YugabyteDB, Inc.

# A table's copy does not hold up the other tables of the subscription.
#
# Each tablesync worker creates a replication origin, and the apply worker
# drops it when the table becomes READY.  Both lock pg_replication_origin, and
# YugabyteDB keeps that lock until the transaction commits.  Created in the
# copy transaction, the origin kept the lock for the whole copy, so no other
# table could start its copy or become READY until the copy committed.
#
# Triggers hold both copies open, tab_free's only until tab_held's copy is
# running.  tab_free must then become READY while tab_held's copy is still
# held.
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

my $tables = q{
	CREATE TABLE tab_held (a int PRIMARY KEY);
	CREATE TABLE tab_free (a int PRIMARY KEY);
};
$node_publisher->safe_psql('postgres', qq{
	$tables
	INSERT INTO tab_held SELECT generate_series(1, 3);
	INSERT INTO tab_free SELECT generate_series(1, 3);
	CREATE PUBLICATION tap_pub_origin FOR TABLE tab_held, tab_free;
});

# Each table's copy waits for a file named after it.  The subscriber runs on
# this host, so it sees the files.  The wait is bounded so a failed run cannot
# hold a worker forever.
my $gates = PostgreSQL::Test::Utils::tempdir();
$node_subscriber->safe_psql('postgres', qq{
	$tables
	CREATE FUNCTION tab_hold() RETURNS trigger LANGUAGE plpgsql AS \$\$
	BEGIN
		RAISE LOG '% copies row %', TG_TABLE_NAME, NEW.a;
		FOR i IN 1..600 LOOP
			EXIT WHEN (pg_stat_file('$gates/' || TG_TABLE_NAME, true)).modification IS NOT NULL;
			PERFORM pg_sleep(0.5);
		END LOOP;
		RETURN NEW;
	END \$\$;
	CREATE TRIGGER tab_hold BEFORE INSERT ON tab_held
		FOR EACH ROW EXECUTE FUNCTION tab_hold();
	CREATE TRIGGER tab_hold BEFORE INSERT ON tab_free
		FOR EACH ROW EXECUTE FUNCTION tab_hold();
	ALTER TABLE tab_held ENABLE ALWAYS TRIGGER tab_hold;
	ALTER TABLE tab_free ENABLE ALWAYS TRIGGER tab_hold;
});

my $log_offset = -s $node_subscriber->logfile;
my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION tap_sub_origin CONNECTION '$publisher_connstr' "
	  . "PUBLICATION tap_pub_origin");

# Both copies run at once: tab_free's started first or is held behind
# tab_held's, and neither creates its origin in the copy transaction.
$node_subscriber->wait_for_log(qr/tab_held copies row/, $log_offset);
$node_subscriber->wait_for_log(qr/tab_free copies row/, $log_offset);
pass('two copies run at once');

append_to_file("$gates/tab_free", '');
ok( $node_subscriber->poll_query_until('postgres',
		"SELECT srsubstate = 'r' FROM pg_subscription_rel WHERE srrelid = 'tab_free'::regclass"),
	'a table becomes READY while another copy runs');
is( $node_subscriber->safe_psql('postgres',
		"SELECT srsubstate FROM pg_subscription_rel WHERE srrelid = 'tab_held'::regclass"),
	'd', 'and that copy is still held');

append_to_file("$gates/tab_held", '');
ok( $node_subscriber->poll_query_until('postgres',
		"SELECT count(*) = 0 FROM pg_subscription_rel WHERE srsubstate <> 'r'"),
	'the held table synchronizes once released');
is( $node_subscriber->safe_psql('postgres',
		"SELECT (SELECT count(*) FROM tab_held) || '/' || (SELECT count(*) FROM tab_free)"),
	'3/3', 'each table was copied once');

my $log = slurp_file($node_subscriber->logfile, $log_offset);
unlike($log, qr/lock timeout/, 'no worker gave up on a lock');

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub_origin");

done_testing();
