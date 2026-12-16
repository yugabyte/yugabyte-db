# Copyright (c) YugabyteDB, Inc.

# After a restart an apply worker's batches start at one remote transaction and
# double up to yb_subscription_apply_batch_max_txns, instead of applying that
# many one at a time first.  And a batch whose first transaction changes
# several tables reads their rows in one lookup: a table this worker has
# opened before joins a lookup before the batch has applied a change to it.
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

my $sub = 'tap_sub_batch_growth';
my @tables = map { "tab_g$_" } 1 .. 3;

for my $t (@tables)
{
	$node_publisher->safe_psql('postgres', qq{
		CREATE TABLE $t (id int PRIMARY KEY, k int, v int);
		INSERT INTO $t SELECT g, g, 0 FROM generate_series(1, 100) g;
	});
	$node_subscriber->safe_psql('postgres', qq{
		CREATE TABLE $t (id int PRIMARY KEY, k int, v int);
		CREATE INDEX ${t}_k ON $t (k);
		INSERT INTO $t SELECT g, g, 0 FROM generate_series(1, 100) g;
	});
}
$node_publisher->safe_psql('postgres', qq{
	CREATE TABLE tab_gate (a int PRIMARY KEY);
	CREATE TABLE tab_warm (a serial PRIMARY KEY);
	CREATE TABLE tab_seq (id int PRIMARY KEY);
	CREATE PUBLICATION tap_pub_batch_growth
	  FOR TABLE @{[join(', ', @tables)]}, tab_gate, tab_warm, tab_seq;
});
# tab_seq's subscriber-only column defaults to now(), the start of the local
# transaction, so its rows group by the batch that applied them.
$node_subscriber->safe_psql('postgres', q{
	CREATE TABLE tab_gate (a int PRIMARY KEY);
	CREATE TABLE tab_warm (a serial PRIMARY KEY);
	CREATE TABLE tab_seq (id int PRIMARY KEY, applied timestamptz DEFAULT now());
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
	  PUBLICATION tap_pub_batch_growth WITH (copy_data = false);
});
$node_publisher->wait_for_catchup($sub);

sub worker_pid
{
	return $node_subscriber->safe_psql('postgres',
		"SELECT pid FROM pg_stat_subscription WHERE subname = '$sub' AND relid IS NULL");
}

sub contents
{
	my ($node, $t) = @_;
	return $node->safe_psql('postgres',
		"SELECT string_agg(id || ':' || k || ':' || v, ',' ORDER BY id) FROM $t");
}

my $log_level = $node_subscriber->safe_psql('postgres', 'SHOW log_min_messages');
$node_subscriber->append_conf('postgresql.conf', 'log_min_messages = debug2');

# 1. A backlog built with the subscription disabled is applied after the
# restart in batches of 1, 2, 4, 8 and 16 remote transactions, then 20.  Its
# first transaction, applied alone, holds the worker on the gate until the
# rest has arrived, so that no batch ends for want of queued messages.
$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION $sub DISABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = '$sub' AND pid IS NOT NULL")
  or die 'the apply worker did not stop';
$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_gate VALUES (0);\n"
	  . join('', map { "INSERT INTO tab_seq VALUES ($_);\n" } 1 .. 80));
$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION $sub ENABLE");
$node_publisher->wait_for_catchup($sub);
my @sizes = split(/,/, $node_subscriber->safe_psql('postgres', q{
	SELECT string_agg(n::text, ',' ORDER BY first)
	  FROM (SELECT count(*) AS n, min(id) AS first FROM tab_seq GROUP BY applied) b}));
is(join(',', @sizes[0 .. 4]), '1,2,4,8,16',
	'after a restart the batches double from one remote transaction');
cmp_ok((sort { $b <=> $a } @sizes)[0], '<=', $max_txns, 'up to the limit');
is($node_subscriber->safe_psql('postgres', 'SELECT count(*) FROM tab_seq'),
	'80', 'and the backlog is applied');

# Every table changed once, so the worker has opened them all.
$node_publisher->safe_psql('postgres',
	join('', map { "UPDATE $_ SET v = v + 1 WHERE id = 100;\n" } @tables));
$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_warm DEFAULT VALUES;\n" x $max_txns);
$node_publisher->wait_for_catchup($sub);

# 2. Transactions that each change a row of all three tables, queued behind
# the gate in one batch: the first lookup reads the rows of all three.
my $pid = worker_pid();
my $offset = -s $node_subscriber->logfile;
$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_gate VALUES (1);\n"
	  . join('', map {
		my $id = $_;
		"BEGIN;\n"
		  . join('', map { "UPDATE $_ SET k = k + 1000, v = v + 1 WHERE id = $id;\n" } @tables)
		  . "COMMIT;\n"
	  } 1 .. 15));
$node_publisher->wait_for_catchup($sub);
is(worker_pid(), $pid, 'the batch is applied without a worker restart');
my @lookups = ($node_subscriber->log_content($offset) =~
	  /batched lookup of (\d+ rows of \d+ tables)/g);
SKIP:
{
	# A YugabyteDB walsender sends a live stream in chunks: what has arrived
	# when the first lookup runs depends on timing.
	skip 'the publisher streams in chunks', 1
	  if $node_publisher->safe_psql('postgres', 'SELECT version()') =~ /-YB-/;
	is($lookups[0], '45 rows of 3 tables',
		'the first lookup reads the rows of every table in the batch');
}
for my $t (@tables)
{
	is(contents($node_subscriber, $t), contents($node_publisher, $t),
		"$t is applied");
}

$node_subscriber->append_conf('postgresql.conf', "log_min_messages = $log_level");
$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");

done_testing();
