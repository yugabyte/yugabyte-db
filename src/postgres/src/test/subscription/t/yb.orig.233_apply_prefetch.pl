# Copyright (c) YugabyteDB, Inc.

# Batched lookups (yb_subscription_apply_prefetch_max_rows): the local rows of
# the UPDATEs and DELETEs an apply worker has already received are read in one
# batch, not one read each, and every change still applies as it would with
# its own read: repeated keys, absent rows, rows inserted or moved earlier in
# the batch, and the secondary index kept in step with the table.
#
# A backlog is made as in yb.orig.232_apply_batch.pl: a trigger on the subscriber
# sleeps on a marked row of another table, and what the publisher commits
# meanwhile is queued behind it.
use strict;
use warnings;
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;
use HTTP::Tiny;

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
yb_subscription_apply_prefetch_max_rows = 1024
});
if ($node_subscriber->safe_psql('postgres',
		"SELECT coalesce(current_setting('yb_subscription_apply_prefetch_max_rows', true), '')")
	ne '1024')
{
	plan skip_all => 'cannot set yb_subscription_apply_prefetch_max_rows on the subscriber';
}

my $sub = 'tap_sub_prefetch';

# Read RPCs the subscriber's tablets have served; undef if they cannot be read.
my ($sub_host) = $node_subscriber->connstr =~ /host=(\S+)/;
sub tablet_reads
{
	my $res = HTTP::Tiny->new(timeout => 10)
	  ->get("http://$sub_host:9000/prometheus-metrics");
	return undef unless $res->{success};
	my $n = 0;
	$n += $1
	  while $res->{content} =~
	  /^handler_latency_yb_tserver_TabletServerService_Read_count\{[^}]*\} (\d+)/mg;
	return $n;
}

sub warm_up
{
	$node_publisher->safe_psql('postgres',
		"INSERT INTO tab_warm DEFAULT VALUES;\n" x $max_txns);
	$node_publisher->wait_for_catchup($sub);
}

sub worker_pid
{
	return $node_subscriber->safe_psql('postgres',
		"SELECT pid FROM pg_stat_subscription WHERE subname = '$sub' AND relid IS NULL");
}

# Queue $sql's transactions behind a 3 s sleep on the subscriber, and wait for
# them to be applied.  The sleep stays under the publisher's wal_sender_timeout.
# The same worker must apply them all: one that fails or crashes restarts, and
# its successor gets the same rows in smaller batches.
my $gate = 0;
sub backlog
{
	my ($sql) = @_;
	my $pid = worker_pid();
	$gate++;
	$node_publisher->safe_psql('postgres',
		"INSERT INTO tab_gate VALUES ($gate);\n" . $sql);
	$node_publisher->wait_for_catchup($sub);
	is(worker_pid(), $pid, "backlog $gate is applied without a worker restart");
}

sub contents
{
	my ($node, $table) = @_;
	$table //= 'tab_pf';
	return $node->safe_psql('postgres',
		"SELECT string_agg(a || ':' || k || ':' || v, ',' ORDER BY a) FROM $table");
}

# The same rows found through the secondary index on k.
sub contents_by_index
{
	my ($table) = @_;
	$table //= 'tab_pf';
	return $node_subscriber->safe_psql('postgres', qq{
		SET enable_seqscan = off;
		SET yb_enable_bitmapscan = off;
		SELECT string_agg(a || ':' || k || ':' || v, ',' ORDER BY a)
		  FROM $table WHERE k >= -1000000});
}

$node_publisher->safe_psql('postgres', q{
	CREATE TABLE tab_pf (a int PRIMARY KEY, k int, v text);
	INSERT INTO tab_pf SELECT g, g, 'init' FROM generate_series(1, 200) g;
	CREATE TABLE tab_pf2 (a int PRIMARY KEY, k int, v text);
	INSERT INTO tab_pf2 SELECT g, g, 'init' FROM generate_series(1, 100) g;
	CREATE TABLE tab_gate (a int PRIMARY KEY);
	CREATE TABLE tab_warm (a serial PRIMARY KEY);
	CREATE TABLE tab_full (a int PRIMARY KEY, k int, v text);
	ALTER TABLE tab_full REPLICA IDENTITY FULL;
	INSERT INTO tab_full SELECT g, g, 'init' FROM generate_series(1, 100) g;
	CREATE PUBLICATION tap_pub_prefetch
	  FOR TABLE tab_pf, tab_pf2, tab_gate, tab_warm, tab_full;
});
$node_subscriber->safe_psql('postgres', q{
	CREATE TABLE tab_pf (a int PRIMARY KEY, k int, v text);
	CREATE INDEX tab_pf_k ON tab_pf (k);
	INSERT INTO tab_pf SELECT g, g, 'init' FROM generate_series(1, 200) g;
	CREATE TABLE tab_pf2 (a int PRIMARY KEY, k int, v text);
	CREATE INDEX tab_pf2_k ON tab_pf2 (k);
	INSERT INTO tab_pf2 SELECT g, g, 'init' FROM generate_series(1, 100) g;
	CREATE TABLE tab_gate (a int PRIMARY KEY);
	CREATE TABLE tab_warm (a serial PRIMARY KEY);
	CREATE TABLE tab_full (a int PRIMARY KEY, k int, v text);
	CREATE INDEX tab_full_k ON tab_full (k);
	INSERT INTO tab_full SELECT g, g, 'init' FROM generate_series(1, 100) g;
	CREATE FUNCTION tab_gate_sleep() RETURNS trigger LANGUAGE plpgsql AS $$
	BEGIN
		PERFORM pg_sleep(3);
		RETURN NEW;
	END $$;
	CREATE TRIGGER tab_gate_sleep BEFORE INSERT ON tab_gate
	  FOR EACH ROW EXECUTE FUNCTION tab_gate_sleep();
	ALTER TABLE tab_gate ENABLE ALWAYS TRIGGER tab_gate_sleep;
});

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
$node_subscriber->safe_psql('postgres', qq{
	CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_prefetch WITH (copy_data = false);
});
warm_up();

# 100 single-row UPDATEs of an indexed table, one transaction each.
my $reads = tablet_reads();
backlog(join('', map { "UPDATE tab_pf SET k = k + 1000, v = 'u' WHERE a = $_;\n" } 1 .. 100));
my $reads_used = defined $reads ? tablet_reads() - $reads : undef;
is(contents($node_subscriber), contents($node_publisher),
	'a backlog of UPDATEs of an indexed table is applied');
is(contents_by_index(), contents($node_subscriber),
	'the secondary index matches the table');
SKIP:
{
	skip 'cannot read the subscriber tserver metrics', 1 unless defined $reads_used;
	cmp_ok($reads_used, '<', 40, "in far fewer reads than changes ($reads_used)");
}

# The same with the old row sent too (REPLICA IDENTITY FULL), so each UPDATE's
# key is computed twice: one that keeps its key must not end the run.
warm_up();
$reads = tablet_reads();
backlog(join('', map { "UPDATE tab_full SET k = k + 1000, v = 'u' WHERE a = $_;\n" } 1 .. 100));
$reads_used = defined $reads ? tablet_reads() - $reads : undef;
is(contents($node_subscriber, 'tab_full'), contents($node_publisher, 'tab_full'),
	'a backlog of REPLICA IDENTITY FULL UPDATEs is applied');
SKIP:
{
	skip 'cannot read the subscriber tserver metrics', 1 unless defined $reads_used;
	cmp_ok($reads_used, '<', 40,
		"REPLICA IDENTITY FULL: in far fewer reads than changes ($reads_used)");
}

# Changes whose rows the batch must not take from an earlier read.  Row 150 is
# deleted on the subscriber only, so its UPDATE finds nothing, as without
# batching.
warm_up();
$node_subscriber->safe_psql('postgres', 'DELETE FROM tab_pf WHERE a = 150');
backlog(q{
	UPDATE tab_pf SET v = 'first' WHERE a = 110;
	UPDATE tab_pf SET k = k + 1, v = 'second' WHERE a = 110;
	UPDATE tab_pf SET v = 'gone here' WHERE a = 150;
	INSERT INTO tab_pf VALUES (300, 300, 'new');
	UPDATE tab_pf SET k = 301, v = 'new, updated' WHERE a = 300;
	DELETE FROM tab_pf WHERE a = 120;
	INSERT INTO tab_pf VALUES (120, 1120, 'back');
	UPDATE tab_pf SET a = 320 WHERE a = 130;
	UPDATE tab_pf SET k = 1320, v = 'moved' WHERE a = 320;
	BEGIN;
	UPDATE tab_pf SET v = 'before an insert' WHERE a = 160;
	INSERT INTO tab_pf VALUES (310, 310, 'inserted in a run');
	UPDATE tab_pf SET v = 'updated in a run' WHERE a = 310;
	DELETE FROM tab_pf WHERE a = 161;
	INSERT INTO tab_pf VALUES (161, 161, 'deleted and inserted in a run');
	UPDATE tab_pf SET v = 'and updated' WHERE a = 161;
	COMMIT;
	BEGIN;
	UPDATE tab_pf SET v = 'one txn' WHERE a = 140;
	DELETE FROM tab_pf WHERE a = 141;
	UPDATE tab_pf SET v = 'one txn again' WHERE a = 140;
	COMMIT;
});
my $expected = $node_publisher->safe_psql('postgres',
	"SELECT string_agg(a || ':' || k || ':' || v, ',' ORDER BY a) FROM tab_pf WHERE a <> 150");
is(contents($node_subscriber), $expected,
	'repeated keys, absent, inserted, re-inserted and moved rows apply as without batching');
is(contents_by_index(), contents($node_subscriber),
	'the secondary index still matches the table');

# Transactions that each update a row of two indexed tables: once both have
# been applied in the local transaction, one lookup reads the rows of both.
# Built with the subscription disabled, so that they stream back to back: a
# YugabyteDB walsender sends a live stream in chunks, and a batch closes in the
# pause between two.  The enable restarts the worker, whose warm-up
# the tab_warm rows take; the gate row after them holds the worker
# until the rest has arrived, so that a lookup can look ahead at it.
my $log_level = $node_subscriber->safe_psql('postgres', 'SHOW log_min_messages');
$node_subscriber->append_conf('postgresql.conf', 'log_min_messages = debug2');
my $offset = -s $node_subscriber->logfile;
$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION $sub DISABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = '$sub' AND pid IS NOT NULL")
  or die 'the apply worker did not stop';
$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_warm DEFAULT VALUES;\n" x ($max_txns + 1)
	  . "INSERT INTO tab_gate VALUES (" . ++$gate . ");\n"
	  . join('', map {
		"BEGIN;\nUPDATE tab_pf SET v = 'both' WHERE a = " . (169 + $_) . ";\n"
		  . "UPDATE tab_pf2 SET k = k + 500, v = 'both' WHERE a = $_;\nCOMMIT;\n"
	  } 1 .. 30));
$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION $sub ENABLE");
$node_publisher->wait_for_catchup($sub);
$node_subscriber->append_conf('postgresql.conf', "log_min_messages = $log_level");
unlike($node_subscriber->log_content($offset), qr/The batched attempt failed/,
	'no batch of the two-table transactions fails');
is(contents($node_subscriber, 'tab_pf2'), contents($node_publisher, 'tab_pf2'),
	'changes to two indexed tables are applied');
is($node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_pf WHERE v = 'both'"),
	'30', 'including those to the first');
is(contents_by_index('tab_pf2'), contents($node_subscriber, 'tab_pf2'),
	'the second table\'s secondary index matches it');
like($node_subscriber->log_content($offset),
	qr/batched lookup of \d+ rows of 2 tables/,
	'one lookup reads the rows of both tables');

# With the setting at 0 each change reads its own row.
$node_subscriber->append_conf('postgresql.conf',
	'yb_subscription_apply_prefetch_max_rows = 0');
SKIP:
{
	skip 'cannot change the subscriber configuration', 2
	  if $node_subscriber->safe_psql('postgres',
		'SHOW yb_subscription_apply_prefetch_max_rows') ne '0';
	warm_up();
	$reads = tablet_reads();
	backlog(join('', map { "UPDATE tab_pf SET v = 'off' WHERE a = $_;\n" } 1 .. 50));
	$reads_used = defined $reads ? tablet_reads() - $reads : undef;
	is( $node_subscriber->safe_psql('postgres',
			"SELECT count(*) FROM tab_pf WHERE v = 'off'"),
		'50', 'the UPDATEs apply with the setting off');
	skip 'cannot read the subscriber tserver metrics', 1 unless defined $reads_used;
	cmp_ok($reads_used, '>=', 50, "each reads its row ($reads_used)");
}

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");

done_testing();
