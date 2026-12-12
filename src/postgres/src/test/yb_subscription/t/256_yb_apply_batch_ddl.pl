# Copyright (c) YugabyteDB, Inc.

# A schema-changing DDL replayed inside an open apply batch.
#
# The rows the batch wrote before the DDL are still in pggate's buffer when the
# DDL runs: YbExecuteReplicatedDdl does not send them first, as
# apply_handle_truncate does.  pggate sends them before each DocDB schema
# change in transactional DDL mode, which replay requires.  This checks that an
# added column, a table rewrite, whose copy reads the old table, and a drop all
# see those rows, and that none of them fails the batch.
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
	plan skip_all => 'the DDL capture is the YugabyteDB extension';
}
if ($node_subscriber->safe_psql('postgres',
		"SELECT coalesce(current_setting('yb_subscription_replicate_ddl', true), 'missing')")
	eq 'missing')
{
	plan skip_all => 'subscriber was not built with yb_subscription_replicate_ddl';
}
if ($node_subscriber->safe_psql('postgres',
		"SELECT current_setting('yb_ddl_transaction_block_enabled', true)") ne 'on')
{
	plan skip_all => 'subscriber runs without transactional DDL';
}

# A batch is bounded by its transaction count only, and each case fits in one.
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
my $sub = 'tap_sub_batch_ddl';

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

# The subscriber's tables have no key, so a row applied twice shows.  Their
# UPDATEs then match on the whole row, which needs REPLICA IDENTITY FULL on the
# publisher.
pub_query(q{
	CREATE EXTENSION yb_xcluster_ddl_replication;
	CREATE TABLE tab1 (a int PRIMARY KEY, b int);
	CREATE TABLE tab2 (a int PRIMARY KEY, b int);
	CREATE TABLE tab3 (a int PRIMARY KEY);
	CREATE TABLE tab_gate (a int PRIMARY KEY);
	CREATE TABLE tab_warm (a int PRIMARY KEY);
	ALTER TABLE tab1 REPLICA IDENTITY FULL;
	ALTER TABLE tab2 REPLICA IDENTITY FULL;
	CREATE PUBLICATION tap_pub_batch_ddl FOR ALL TABLES;
});
set_capture('RESET yb_xcluster_ddl_replication.TEST_replication_role_override');
set_capture('SET yb_xcluster_ddl_replication.capture_for_logical_replication = on');
sub_query(q{
	CREATE EXTENSION yb_xcluster_ddl_replication;
	CREATE TABLE tab1 (a int, b int);
	CREATE TABLE tab2 (a int, b int);
	CREATE TABLE tab3 (a int);
	CREATE TABLE tab_gate (a int);
	CREATE TABLE tab_warm (a int);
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
		"SELECT count(*) FROM pg_publication_tables WHERE pubname = 'tap_pub_batch_ddl' AND schemaname = 'yb_xcluster_ddl_replication'")
	eq '0')
{
	plan skip_all => 'the YugabyteDB publisher does not publish its DDL queue';
}

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
sub_query(
	"CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr' PUBLICATION tap_pub_batch_ddl");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_subscription_rel WHERE srsubstate <> 'r'")
  or die 'the subscription did not synchronize';

$node_publisher->wait_for_catchup($sub);

my $log_level = sub_query('SHOW log_min_messages');
$node_subscriber->append_conf('postgresql.conf', 'log_min_messages = debug2');

sub worker_pid
{
	return sub_query(
		"SELECT pid FROM pg_stat_subscription WHERE subname = '$sub' AND relid IS NULL");
}

sub contents
{
	my ($node, $t) = @_;
	return $node->safe_psql('postgres',
		"SELECT count(*) || ':' || coalesce(string_agg(t::text, ',' ORDER BY t::text), '') FROM $t t");
}

my $gate = 0;
my $warm = 0;

# Runs $case's transactions on the publisher behind a gate, which holds the
# worker until they have all arrived, so that they join the gate's batch.
# $ddl_at is the DDL's transaction, counting from 1 at the first of @xacts.
sub run_case
{
	my ($case, $ddl_at, @xacts) = @_;

	# Each commit doubles the batch limit, and a restart starts it over.
	pub_query(join('', map { $warm++; "INSERT INTO tab_warm VALUES ($warm);\n" } 1 .. 8));
	$node_publisher->wait_for_catchup($sub);

	my $pid = worker_pid();
	my $offset = -s $node_subscriber->logfile;

	$gate++;
	pub_query(join("\n", "INSERT INTO tab_gate VALUES ($gate);", @xacts));
	$node_publisher->wait_for_catchup($sub);

	my $log = $node_subscriber->log_content($offset);
	my @sizes = ($log =~ /YB_PG_SUB: batch of (\d+) remote transactions/g);
	note("$case: batch sizes " . join(',', @sizes));

	# The batch that commits after the DDL is the one it ran in.
	my ($after_ddl) = $log =~
	  /logical replication replayed replicated DDL.*?YB_PG_SUB: batch of (\d+) remote transactions/s;
	cmp_ok($after_ddl // 0, '>=', $ddl_at,
		"$case: the DDL ran in a batch with the transactions before it");
	is(worker_pid(), $pid, "$case: the apply worker did not restart");
	my @errors = ($log =~ /^.*(?:\bERROR:|will apply the transaction).*$/mg);
	is(join("\n", @errors), '', "$case: no apply error");
	return;
}

# (a) An added column, after inserts and updates of the same table, with rows
# that use it in the DDL's own transaction and after it.
run_case(
	'add column', 3,
	'INSERT INTO tab1 SELECT g, g FROM generate_series(1, 5) g;',
	'UPDATE tab1 SET b = b + 100 WHERE a <= 2;',
	q{BEGIN;
	  INSERT INTO tab1 VALUES (6, 6);
	  ALTER TABLE tab1 ADD COLUMN c int DEFAULT 7;
	  INSERT INTO tab1 VALUES (7, 7, 70);
	  UPDATE tab1 SET c = 30 WHERE a = 3;
	  COMMIT;},
	'INSERT INTO tab1 VALUES (8, 8, 80);',
	'UPDATE tab1 SET c = c + 1 WHERE a IN (1, 8);');
is(contents($node_subscriber, 'tab1'), contents($node_publisher, 'tab1'),
	'add column: tab1 matches the publisher');

# (b) A rewrite, whose copy reads the rows written before it in its own
# transaction and in the batch's earlier ones.  No UPDATE in or after the
# rewrite's transaction: past the rewrite the publisher no longer sends the
# table as REPLICA IDENTITY FULL, which these tables need to apply one.
run_case(
	'rewrite', 3,
	'INSERT INTO tab2 SELECT g, g FROM generate_series(1, 5) g;',
	'UPDATE tab2 SET b = b + 100 WHERE a <= 2;',
	q{BEGIN;
	  INSERT INTO tab2 VALUES (6, 6), (7, 7);
	  ALTER TABLE tab2 ALTER COLUMN b TYPE bigint USING b::bigint;
	  INSERT INTO tab2 VALUES (8, 8000000000);
	  COMMIT;},
	'INSERT INTO tab2 VALUES (9, 9000000000);');
is( sub_query('SELECT string_agg(DISTINCT t::text, \',\' ORDER BY t::text) FROM tab2 t'),
	pub_query('SELECT string_agg(t::text, \',\' ORDER BY t::text) FROM tab2 t'),
	'rewrite: the copy saw every row written before it');
TODO:
{
	# The publisher streams the rows its rewrite copied as INSERTs in the
	# DDL's transaction, ahead of the queue row, and the subscriber's own
	# rewrite copies them again.
	local $TODO = "a YugabyteDB publisher streams a table rewrite's copy";
	is(contents($node_subscriber, 'tab2'), contents($node_publisher, 'tab2'),
		'rewrite: tab2 has every row once');
}
is(sub_query(
		"SELECT format_type(atttypid, atttypmod) FROM pg_attribute WHERE attrelid = 'tab2'::regclass AND attname = 'b'"),
	'bigint', 'rewrite: the column has the new type');

# (c) A drop of a table the batch wrote to, with the batch going on after it.
run_case(
	'drop', 2,
	'INSERT INTO tab3 SELECT g FROM generate_series(1, 5) g;',
	'DROP TABLE tab3;',
	'INSERT INTO tab_warm VALUES (1000);');
is(sub_query("SELECT count(*) FROM pg_class WHERE relname = 'tab3'"),
	'0', 'drop: the table is gone');
is(contents($node_subscriber, 'tab_warm'), contents($node_publisher, 'tab_warm'),
	'drop: the batch went on after it');

$node_subscriber->append_conf('postgresql.conf', "log_min_messages = $log_level");
sub_query("DROP SUBSCRIPTION $sub");
sub_query(
	"DO \$\$ BEGIN EXECUTE format('ALTER DATABASE %I RESET yb_subscription_replicate_ddl', current_database()); END \$\$"
);
set_capture('RESET yb_xcluster_ddl_replication.capture_for_logical_replication');

done_testing();
