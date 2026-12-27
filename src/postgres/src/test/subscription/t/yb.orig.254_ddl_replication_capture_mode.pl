# Copyright (c) YugabyteDB, Inc.

# The extension's capture for logical replication subscribers
# (yb_xcluster_ddl_replication.capture_for_logical_replication).
#
# - A statement the subscriber cannot replay runs on the publisher anyway.  Its
#   queue entry says why, and the subscriber stops there until the operator
#   makes the change by hand and marks the entry done.
# - An added column whose default is not immutable is such a statement: each
#   side would fill existing rows with its own values.
# - Publication commands are queued, and the subscriber follows the table list
#   of the publication it subscribes to.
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
	plan skip_all => 'the capture is the YugabyteDB extension';
}
if ($node_subscriber->safe_psql('postgres',
		"SELECT coalesce(current_setting('yb_subscription_replicate_ddl', true), 'missing')")
	eq 'missing')
{
	plan skip_all => 'subscriber was not built with yb_subscription_replicate_ddl';
}

my $queue = 'yb_xcluster_ddl_replication.ddl_queue';
my $done  = 'yb_xcluster_ddl_replication.replicated_ddls';

sub sub_query
{
	return $node_subscriber->safe_psql('postgres', $_[0]);
}

sub pub_query
{
	return $node_publisher->safe_psql('postgres', $_[0]);
}

sub set_capture
{
	my ($action) = @_;
	pub_query(
		"DO \$\$ BEGIN EXECUTE format('ALTER DATABASE %I $action', current_database()); END \$\$");
	return;
}

# The newest queue entry on the publisher.
sub last_entry
{
	my ($field) = @_;
	return pub_query(
		"SELECT $field FROM $queue ORDER BY ddl_end_time DESC LIMIT 1");
}

# Does what the operator does for an entry the subscriber stopped on.
sub resume_by_hand
{
	my ($statement) = @_;
	my $key = last_entry("ddl_end_time || ',' || query_id");
	sub_query(qq{
		$statement;
		INSERT INTO $done VALUES ($key, '{"query": "by hand"}');
	});
	return;
}

my $tables = q{
	CREATE TABLE tab_x (a int PRIMARY KEY, b text);
	CREATE TABLE tab_p1 (a int PRIMARY KEY);
	CREATE TABLE tab_p2 (a int PRIMARY KEY);
};
$node_publisher->safe_psql('postgres', qq{
	CREATE EXTENSION yb_xcluster_ddl_replication;
	$tables
	INSERT INTO tab_x VALUES (1, 'one');
	INSERT INTO tab_p1 VALUES (1);
	INSERT INTO tab_p2 VALUES (1);
	CREATE PUBLICATION tap_pub_all FOR ALL TABLES;
	DROP FOREIGN DATA WRAPPER IF EXISTS tap_fdw;
	CREATE FOREIGN DATA WRAPPER tap_fdw;
});
# The database outlives the test, and an xCluster role (which the override
# left by other tests gives) keeps xCluster's rules.
set_capture('RESET yb_xcluster_ddl_replication.TEST_replication_role_override');
set_capture('SET yb_xcluster_ddl_replication.capture_for_logical_replication = on');
$node_subscriber->safe_psql('postgres', qq{
	CREATE EXTENSION yb_xcluster_ddl_replication;
	$tables
	CREATE FOREIGN DATA WRAPPER tap_fdw;
	DO \$\$ BEGIN EXECUTE format('ALTER DATABASE %I SET yb_subscription_replicate_ddl = on',
		current_database()); END \$\$;
});

if (pub_query(
		"SELECT count(*) FROM pg_publication_tables WHERE schemaname = 'yb_xcluster_ddl_replication'")
	eq '0')
{
	plan skip_all => 'the YugabyteDB publisher does not publish its DDL queue';
}

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
my $sub = 'tap_sub_capture';
$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr' PUBLICATION tap_pub_all");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_subscription_rel WHERE srsubstate <> 'r'")
  or die 'the subscription did not synchronize';

# An immutable default is replayed.
pub_query('ALTER TABLE tab_x ADD COLUMN d int DEFAULT 7');
pub_query("INSERT INTO tab_x VALUES (2, 'two', 8)");
ok( $node_subscriber->poll_query_until('postgres',
		"SELECT count(*) = 1 FROM tab_x WHERE a = 2"),
	'an added column with an immutable default replicates');
is(sub_query("SELECT string_agg(a || '/' || d, ',' ORDER BY a) FROM tab_x"),
	'1/7,2/8', 'existing rows have the default');

# now() is not.
my $log_offset = -s $node_subscriber->logfile;
pub_query('ALTER TABLE tab_x ADD COLUMN t timestamptz DEFAULT now()');
is(last_entry("yb_data->>'unsupported'"),
	'the default of added column "t" is not immutable',
	'the publisher runs a non-immutable default and queues why');
pub_query("INSERT INTO tab_x VALUES (3, 'three', 9, '2001-02-03 04:05:06+00')");
$node_subscriber->wait_for_log(
	qr/replicated DDL cannot be replayed: the default of added column "t" is not immutable/,
	$log_offset);
pass('the subscriber stops on it');
resume_by_hand("ALTER TABLE tab_x ADD COLUMN t timestamptz");
ok( $node_subscriber->poll_query_until('postgres',
		"SELECT count(*) = 1 FROM tab_x WHERE a = 3"),
	'and goes on once the operator made the change');

# A statement xCluster rejects.  The wrapper was created on both sides before
# the subscription.
$log_offset = -s $node_subscriber->logfile;
my $alter_fdw = "ALTER FOREIGN DATA WRAPPER tap_fdw OPTIONS (ADD tap_opt '1')";
pub_query($alter_fdw);
is(last_entry("yb_data->>'unsupported'"), 'ALTER FOREIGN DATA WRAPPER is not replicated',
	'the publisher runs a statement outside the replicated set and queues why');
pub_query("INSERT INTO tab_x VALUES (4, 'four', 10, NULL)");
$node_subscriber->wait_for_log(
	qr/replicated DDL cannot be replayed: ALTER FOREIGN DATA WRAPPER is not replicated/,
	$log_offset);
resume_by_hand($alter_fdw);
ok( $node_subscriber->poll_query_until('postgres',
		"SELECT count(*) = 1 FROM tab_x WHERE a = 4"),
	'the subscriber goes on past it once marked done');

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");

# A subscription to a publication of some tables, with the queue among them.
$node_subscriber->safe_psql('postgres', 'TRUNCATE tab_p1, tab_p2');
pub_query("CREATE PUBLICATION tap_pub_some FOR TABLE tab_p1, $queue");
$sub = 'tap_sub_capture2';
$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr' PUBLICATION tap_pub_some");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_subscription_rel WHERE srsubstate <> 'r'")
  or die 'the second subscription did not synchronize';

my $members = qq{
	SELECT string_agg(srrelid::regclass::text, ',' ORDER BY srrelid::regclass::text)
	FROM pg_subscription_rel r JOIN pg_subscription s ON s.oid = r.srsubid
	WHERE s.subname = '$sub' AND srrelid <> '$queue'::regclass};
is(sub_query($members), 'tab_p1', 'the subscription starts with the published table');

pub_query('ALTER PUBLICATION tap_pub_some ADD TABLE tab_p2');
ok( $node_subscriber->poll_query_until('postgres',
		"SELECT count(*) = 1 FROM tab_p2"),
	'a table added to the publication is copied');
pub_query('INSERT INTO tab_p2 VALUES (2)');
ok( $node_subscriber->poll_query_until('postgres',
		"SELECT count(*) = 2 FROM tab_p2"),
	'and replicated from then on');

pub_query('ALTER PUBLICATION tap_pub_some DROP TABLE tab_p1');
pub_query('INSERT INTO tab_p1 VALUES (2)');
pub_query('INSERT INTO tab_p2 VALUES (3)');
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 3 FROM tab_p2")
  or die 'replication stopped after the table was dropped from the publication';
is(sub_query($members), 'tab_p2', 'a table dropped from the publication leaves the subscription');
is(sub_query('SELECT count(*) FROM tab_p1'), '1', 'and gets no more rows');

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");
$node_subscriber->safe_psql('postgres',
	"DO \$\$ BEGIN EXECUTE format('ALTER DATABASE %I RESET yb_subscription_replicate_ddl', current_database()); END \$\$"
);
set_capture('RESET yb_xcluster_ddl_replication.capture_for_logical_replication');

done_testing();
