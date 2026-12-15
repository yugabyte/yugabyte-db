# Copyright (c) YugabyteDB, Inc.

# A replicated UPDATE of a row the apply worker read maintains the secondary
# indexes as an SQL UPDATE does: an index none of whose columns changed is not
# written, and every other index ends in step with its table, whichever kind
# of column changed - a key, an INCLUDE column, an expression's input, a
# partial index's predicate, the primary key.  And a batched lookup is not cut
# at 1024 rows: it covers the whole backlog it can see.
#
# Backlogs are made as in 233_yb_apply_prefetch.pl: a trigger on the
# subscriber sleeps on a gate row, and what the publisher commits meanwhile is
# queued behind it.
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

my $max_txns = 20;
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

my $sub = 'tap_sub_update_indexes';
my $cols = 'id, u, k, a, b, t, flag, v';
my $table = 'CREATE TABLE tab_ix (id int PRIMARY KEY, u int, k int, a int, b int, t text, flag bool, v int)';

$node_publisher->safe_psql('postgres', qq{
	$table;
	INSERT INTO tab_ix SELECT g, g, g, g, g, 'Text' || g, g % 2 = 0, 0
	  FROM generate_series(1, 2000) g;
	CREATE TABLE tab_gate (a int PRIMARY KEY);
	CREATE TABLE tab_warm (a serial PRIMARY KEY);
	CREATE PUBLICATION tap_pub_update_indexes FOR TABLE tab_ix, tab_gate, tab_warm;
});
$node_subscriber->safe_psql('postgres', qq{
	$table;
	INSERT INTO tab_ix SELECT g, g, g, g, g, 'Text' || g, g % 2 = 0, 0
	  FROM generate_series(1, 2000) g;
	CREATE UNIQUE INDEX tab_ix_u ON tab_ix (u);
	CREATE INDEX tab_ix_k ON tab_ix (k);
	CREATE INDEX tab_ix_a ON tab_ix (a) INCLUDE (b);
	CREATE INDEX tab_ix_lower ON tab_ix (lower(t));
	CREATE INDEX tab_ix_part ON tab_ix (k) WHERE flag;
	CREATE TABLE tab_gate (a int PRIMARY KEY);
	CREATE TABLE tab_warm (a serial PRIMARY KEY);
	CREATE FUNCTION tab_gate_sleep() RETURNS trigger LANGUAGE plpgsql AS \$\$
	BEGIN
		PERFORM pg_sleep(3);
		RETURN NEW;
	END \$\$;
	CREATE TRIGGER tab_gate_sleep BEFORE INSERT ON tab_gate
	  FOR EACH ROW EXECUTE FUNCTION tab_gate_sleep();
	ALTER TABLE tab_gate ENABLE ALWAYS TRIGGER tab_gate_sleep;
});

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
$node_subscriber->safe_psql('postgres', qq{
	CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_update_indexes WITH (copy_data = false);
});

sub worker_pid
{
	return $node_subscriber->safe_psql('postgres',
		"SELECT pid FROM pg_stat_subscription WHERE subname = '$sub' AND relid IS NULL");
}

sub warm_up
{
	$node_publisher->safe_psql('postgres',
		"INSERT INTO tab_warm DEFAULT VALUES;\n" x $max_txns);
	$node_publisher->wait_for_catchup($sub);
}

# Queue $sql's transactions behind a 3 s sleep on the subscriber, and wait for
# them to be applied by the same worker: one that fails restarts and applies
# them in smaller batches.
my $gate = 0;
sub backlog
{
	my ($sql) = @_;
	warm_up();
	my $pid = worker_pid();
	$gate++;
	$node_publisher->safe_psql('postgres',
		"INSERT INTO tab_gate VALUES ($gate);\n" . $sql);
	$node_publisher->wait_for_catchup($sub);
	is(worker_pid(), $pid, "backlog $gate is applied without a worker restart");
}

sub rows
{
	my ($node, $where, $settings) = @_;
	return $node->safe_psql('postgres', ($settings // '') . qq{
		SELECT string_agg(row($cols)::text, ',' ORDER BY id) FROM tab_ix WHERE $where});
}

# Each index read on its own, against the table read without indexes.
sub check_indexes
{
	my ($what) = @_;
	my $by_index = q{
		SET enable_seqscan = off;
		SET yb_enable_bitmapscan = off;
	};
	my $no_index = q{
		SET enable_indexscan = off;
		SET enable_indexonlyscan = off;
		SET yb_enable_bitmapscan = off;
	};
	is(rows($node_subscriber, 'true'), rows($node_publisher, 'true'),
		"$what: the table matches the publisher");
	for my $where ('u > -1000000', 'k > -1000000', 'a > -1000000',
		"lower(t) > ''", 'flag AND k > -1000000')
	{
		is(rows($node_subscriber, $where, $by_index),
			rows($node_subscriber, $where, $no_index),
			"$what: the index for $where matches the table");
	}
}

$node_publisher->wait_for_catchup($sub);

# 1. Every kind of UPDATE, in one batch, some rows changed twice.
backlog(join('',
	(map { "UPDATE tab_ix SET v = v + 1 WHERE id = $_;\n" } 1 .. 10),
	(map { "UPDATE tab_ix SET k = k + 10000 WHERE id = $_;\n" } 11 .. 20),
	(map { "UPDATE tab_ix SET u = u + 10000 WHERE id = $_;\n" } 21 .. 30),
	(map { "UPDATE tab_ix SET b = b + 1 WHERE id = $_;\n" } 31 .. 40),
	(map { "UPDATE tab_ix SET a = a + 10000, b = b + 1 WHERE id = $_;\n" } 41 .. 45),
	(map { "UPDATE tab_ix SET t = upper(t) WHERE id = $_;\n" } 46 .. 50),
	(map { "UPDATE tab_ix SET t = t || 'x' WHERE id = $_;\n" } 51 .. 55),
	(map { "UPDATE tab_ix SET flag = NOT flag WHERE id = $_;\n" } 56 .. 65),
	(map { "UPDATE tab_ix SET k = k + 20000 WHERE id = $_ AND flag;\n" } 66 .. 75),
	(map { "UPDATE tab_ix SET id = id + 10000 WHERE id = $_;\n" } 76 .. 80),
	(map { "UPDATE tab_ix SET k = k + 1, v = v + 1 WHERE id = $_;\n" } 1 .. 5, 11 .. 15),
	"UPDATE tab_ix SET u = NULL WHERE id = 90;\n",
	"UPDATE tab_ix SET u = 90 WHERE id = 90;\n"));
check_indexes('every kind of update');

# 2. An UPDATE that changes no indexed column writes no index.  pggate logs
# each write it buffers, by table: the indexes are DocDB tables of their own.
my $offset = -s $node_subscriber->logfile;
$node_subscriber->append_conf('postgresql.conf', 'yb_debug_log_docdb_requests = on');
backlog(join('', map { "UPDATE tab_ix SET v = v + 100 WHERE id = $_;\n" } 101 .. 150));
my $log = $node_subscriber->log_content($offset);
like($log, qr/operation on table tab_ix\b/, 'the table writes are logged');
unlike($log, qr/operation on table tab_ix_/,
	'an update of an unindexed column writes no index');

$offset = -s $node_subscriber->logfile;
backlog(join('', map { "UPDATE tab_ix SET b = b + 100 WHERE id = $_;\n" } 151 .. 160));
$log = $node_subscriber->log_content($offset);
like($log, qr/operation on table tab_ix_a\b/,
	'an update of an INCLUDE column writes its index');
unlike($log, qr/operation on table tab_ix_(u|k|lower|part)\b/,
	'and no other');
$node_subscriber->append_conf('postgresql.conf', 'yb_debug_log_docdb_requests = off');
check_indexes('updates of unindexed and INCLUDE columns');

# 3. A lookup is not cut at 1024 rows: of 1500 UPDATEs in one remote
# transaction, one lookup reads all the worker has received.
my $log_level = $node_subscriber->safe_psql('postgres', 'SHOW log_min_messages');
$node_subscriber->append_conf('postgresql.conf', 'log_min_messages = debug2');
$offset = -s $node_subscriber->logfile;
backlog("BEGIN;\n"
	  . join('', map { "UPDATE tab_ix SET k = k + 30000 WHERE id = $_;\n" } 201 .. 1700)
	  . "COMMIT;\n");
$node_subscriber->append_conf('postgresql.conf', "log_min_messages = $log_level");
$log = $node_subscriber->log_content($offset);
my ($largest) = sort { $b <=> $a } ($log =~ /batched lookup of (\d+) rows/g);
# The read-ahead takes what the connection has buffered while the gate held the
# worker, which depends on message size, so the lookup need not reach all 1500.
cmp_ok($largest // 0, '>', 1024, 'one lookup reads more than 1024 rows');
unlike($log, qr/The batched attempt failed/, 'and the batch does not fail');
check_indexes('a lookup of 1500 rows');

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");

done_testing();
