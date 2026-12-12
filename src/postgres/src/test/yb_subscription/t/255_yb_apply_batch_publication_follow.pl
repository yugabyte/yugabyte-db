# Copyright (c) YugabyteDB, Inc.

# A replicated ALTER PUBLICATION ... ADD TABLE in the middle of an apply batch.
#
# Following it makes the apply worker restart once the transaction commits,
# since a YugabyteDB walsender reads its publication's tables only when it
# starts streaming.  The restart comes after the remote commit, which a batch
# may leave open for the next remote transaction; exiting then rolls back the
# whole batch, the DDL with it, and the worker applies it again from the batch's
# start.  Nothing is lost, because the progress row rolls back too, but the
# follow is retried until it is the last transaction of its batch.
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
	plan skip_all => 'the publication follow is for a YugabyteDB publisher';
}
if ($node_subscriber->safe_psql('postgres',
		"SELECT coalesce(current_setting('yb_subscription_replicate_ddl', true), 'missing')")
	eq 'missing')
{
	plan skip_all => 'subscriber was not built with yb_subscription_replicate_ddl';
}

# The batch is bounded by its transaction count only.
my $max_txns = 64;
$node_subscriber->append_conf(
	'postgresql.conf', qq{
yb_subscription_apply_batch_max_txns = $max_txns
yb_subscription_apply_batch_max_delay_ms = 20000
});
if ($node_subscriber->safe_psql('postgres',
		"SELECT coalesce(current_setting('yb_subscription_apply_batch_max_txns', true), '')")
	ne "$max_txns")
{
	plan skip_all => 'cannot set the batching settings on the subscriber';
}

my $queue = 'yb_xcluster_ddl_replication.ddl_queue';
my $sub = 'tap_sub_batch_pubfollow';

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

# The subscriber's tables have no key, so a row applied twice shows.
pub_query(qq{
	CREATE EXTENSION yb_xcluster_ddl_replication;
	CREATE TABLE tab_a (a int PRIMARY KEY);
	CREATE TABLE tab_new (a int PRIMARY KEY);
	CREATE TABLE tab_gate (a int PRIMARY KEY);
	INSERT INTO tab_new VALUES (1);
	CREATE PUBLICATION tap_pub_pubfollow FOR TABLE tab_a, tab_gate, $queue;
});
set_capture('RESET yb_xcluster_ddl_replication.TEST_replication_role_override');
set_capture('SET yb_xcluster_ddl_replication.capture_for_logical_replication = on');
sub_query(q{
	CREATE EXTENSION yb_xcluster_ddl_replication;
	CREATE TABLE tab_a (a int);
	CREATE TABLE tab_new (a int);
	CREATE TABLE tab_gate (a int);
	CREATE FUNCTION tab_gate_sleep() RETURNS trigger LANGUAGE plpgsql AS $$
	BEGIN
		PERFORM pg_sleep(3);
		RETURN NEW;
	END $$;
	CREATE TRIGGER tab_gate_sleep BEFORE INSERT ON tab_gate
	  FOR EACH ROW EXECUTE FUNCTION tab_gate_sleep();
	ALTER TABLE tab_gate ENABLE ALWAYS TRIGGER tab_gate_sleep;
	DO $$ BEGIN EXECUTE format('ALTER DATABASE %I SET yb_subscription_replicate_ddl = on',
		current_database()); END $$;
});

if (pub_query(
		"SELECT count(*) FROM pg_publication_tables WHERE pubname = 'tap_pub_pubfollow' AND schemaname = 'yb_xcluster_ddl_replication'")
	eq '0')
{
	plan skip_all => 'the YugabyteDB publisher does not publish its DDL queue';
}

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
sub_query(
	"CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr' PUBLICATION tap_pub_pubfollow");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_subscription_rel WHERE srsubstate <> 'r'")
  or die 'the subscription did not synchronize';
$node_publisher->wait_for_catchup($sub);

# Before the backlog, which must have the ALTER PUBLICATION at a known offset.
pub_query('INSERT INTO tab_new VALUES (2)');
$node_publisher->wait_for_catchup($sub);

my $log_level = sub_query('SHOW log_min_messages');
$node_subscriber->append_conf('postgresql.conf', 'log_min_messages = debug2');

# A backlog built with the subscription disabled.  The worker starts on the
# gate, applied alone, and the rest arrives while it sleeps there.  After that,
# batches hold 1, 2, 4, 8 and 16 remote transactions, at offsets 1, 2-3, 4-7,
# 8-15 and 16-31 from the gate, so the ALTER PUBLICATION at offset 30 is kept
# open in the batch of 16.  A retry starts at that batch, with no gate, so how
# many more it takes depends on how much of the stream has arrived; the first
# transaction after a restart is applied on its own, which bounds them.
my $before = 29;
my $after  = 20;
my $offset = -s $node_subscriber->logfile;
sub_query("ALTER SUBSCRIPTION $sub DISABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = '$sub' AND pid IS NOT NULL")
  or die 'the apply worker did not stop';
pub_query(
	"INSERT INTO tab_gate VALUES (0);\n"
	  . join('', map { "INSERT INTO tab_a VALUES ($_);\n" } 1 .. $before)
	  . "ALTER PUBLICATION tap_pub_pubfollow ADD TABLE tab_new;\n"
	  . join('', map {
		my $i = $before + $_;
		"INSERT INTO tab_a VALUES ($i);\nINSERT INTO tab_new VALUES ($i);\n"
	  } 1 .. $after));
sub_query("ALTER SUBSCRIPTION $sub ENABLE");

ok( $node_subscriber->poll_query_until('postgres', qq{
		SELECT count(*) = 1 FROM pg_subscription_rel
		WHERE srrelid = 'tab_new'::regclass AND srsubstate = 'r'}),
	'the table added to the publication is synchronized');
$node_publisher->wait_for_catchup($sub);

pub_query('INSERT INTO tab_a VALUES (1000); INSERT INTO tab_new VALUES (1000)');
$node_publisher->wait_for_catchup($sub);
$node_subscriber->poll_query_until('postgres',
	'SELECT count(*) > 0 FROM tab_new WHERE a = 1000')
  or die 'tab_new is not replicated after it was synchronized';

for my $t ('tab_a', 'tab_new')
{
	is( sub_query("SELECT count(*) || '/' || count(DISTINCT a) FROM $t"),
		pub_query("SELECT count(*) || '/' || count(*) FROM $t"),
		"$t has every row once");
	is( sub_query("SELECT string_agg(a::text, ',' ORDER BY a) FROM $t"),
		pub_query("SELECT string_agg(a::text, ',' ORDER BY a) FROM $t"),
		"$t matches the publisher");
}

my $log = $node_subscriber->log_content($offset);
my $restarts = () = $log =~
  /will restart because a replicated DDL added tables to its publication/g;
my $starts = () = $log =~
  /logical replication apply worker for subscription "$sub" has started/g;
my @sizes = ($log =~ /YB_PG_SUB: batch of (\d+) remote transactions/g);
note("publication-follow restarts: $restarts; apply worker starts: $starts");
note('batch sizes: ' . join(',', @sizes));

cmp_ok($restarts, '>=', 1, 'the worker restarts to follow the publication');
TODO:
{
	local $TODO =
	  'a batch left open over a publication follow is rolled back by the restart';
	is($restarts, 1, 'the follow restarts the worker once');
}

$node_subscriber->append_conf('postgresql.conf', "log_min_messages = $log_level");
sub_query("DROP SUBSCRIPTION $sub");
sub_query(
	"DO \$\$ BEGIN EXECUTE format('ALTER DATABASE %I RESET yb_subscription_replicate_ddl', current_database()); END \$\$"
);
set_capture('RESET yb_xcluster_ddl_replication.capture_for_logical_replication');

done_testing();
