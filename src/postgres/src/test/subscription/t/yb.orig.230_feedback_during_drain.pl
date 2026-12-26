# Copyright (c) YugabyteDB, Inc.

# The apply worker keeps confirming to the publisher while it drains a
# backlog.  The walsender sends a backlog at once and then asks for a reply;
# the worker reaches that request only after applying everything before it, so
# a drain longer than wal_sender_timeout would lose its connection.
#
# The drain is made slow with a trigger rather than with volume, so its length
# does not depend on how fast apply is.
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

# Feedback is paced by wal_receiver_status_interval, so the timeout has to be
# longer than it.  Shorten both if the subscriber's configuration is writable.
$node_subscriber->append_conf('postgresql.conf', 'wal_receiver_status_interval = 1s');
my $status_interval = $node_subscriber->safe_psql('postgres',
	"SELECT setting::int FROM pg_settings WHERE name = 'wal_receiver_status_interval'");
plan skip_all => 'wal_receiver_status_interval is 0 on the subscriber'
  if $status_interval == 0;
my $timeout = $status_interval + 2;
my $rows = 4 * $timeout;    # at 0.5 s a row: twice the timeout

my $sub = 'tap_sub_drain';

$node_publisher->safe_psql('postgres', q{
	CREATE TABLE tab_drain (a int PRIMARY KEY);
	CREATE PUBLICATION tap_pub_drain FOR TABLE tab_drain;
});
$node_subscriber->safe_psql('postgres', q{
	CREATE TABLE tab_drain (a int PRIMARY KEY);
	CREATE FUNCTION tab_drain_slow() RETURNS trigger LANGUAGE plpgsql AS
	  $$ BEGIN PERFORM pg_sleep(0.5); RETURN NEW; END $$;
	CREATE TRIGGER tab_drain_slow BEFORE INSERT ON tab_drain
	  FOR EACH ROW EXECUTE FUNCTION tab_drain_slow();
	ALTER TABLE tab_drain ENABLE ALWAYS TRIGGER tab_drain_slow;
});

# Not through "options" in the connection string: the worker sets its own.
# By its own name, as the harness may map 'postgres' to another database.
my $pub_db = $node_publisher->safe_psql('postgres', 'SELECT current_database()');
$node_publisher->safe_psql('postgres',
	qq{ALTER DATABASE "$pub_db" SET wal_sender_timeout = '${timeout}s'});
my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
$node_subscriber->safe_psql('postgres', qq{
	CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_drain WITH (copy_data = false, enabled = false);
});

# One transaction per row; the worker confirms between transactions.
$node_publisher->safe_psql('postgres',
	join('', map { "INSERT INTO tab_drain VALUES ($_);\n" } 1 .. $rows));

$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION $sub ENABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = $rows FROM tab_drain")
  or die "the backlog was not applied";

# A worker whose walsender timed out applies what it had already received and
# then fails on the closed connection.  A row sent after the drain can only
# arrive over a connection that survived or was made again after that failure.
$node_publisher->safe_psql('postgres', "INSERT INTO tab_drain VALUES (0)");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 1 FROM tab_drain WHERE a = 0")
  or die "a row sent after the drain was not applied";
is($node_subscriber->safe_psql('postgres',
		"SELECT apply_error_count FROM pg_stat_subscription_stats WHERE subname = '$sub'"),
	'0', 'the publisher kept the connection for a drain longer than wal_sender_timeout');

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");
$node_publisher->safe_psql('postgres',
	qq{ALTER DATABASE "$pub_db" RESET wal_sender_timeout});

done_testing();
