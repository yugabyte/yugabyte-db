# Copyright (c) YugabyteDB, Inc.

# A randomized workload over tables of every kind apply batching treats
# differently, applied with batching and batched lookups on: from a backlog,
# live, and with the apply worker killed while it drains.  Every table must end
# as the publisher has it, each secondary index must agree with its table, and
# the rows must have been applied in batches.
#
# The tables: primary key only, with a unique and a plain secondary index,
# REPLICA IDENTITY FULL, a check constraint, a stored generated column.  Keys come from small hot sets,
# so remote transactions in one batch keep changing the same rows, and a few
# transactions are large.  The workload is generated from a fixed seed.
use strict;
use warnings;
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;
use Time::HiRes qw(sleep time);

my $node_publisher = PostgreSQL::Test::Cluster->new('publisher');
$node_publisher->init(allows_streaming => 'logical');
$node_publisher->start;

my $node_subscriber = PostgreSQL::Test::Cluster->new('subscriber');
$node_subscriber->init(allows_streaming => 'logical');
$node_subscriber->start;

$node_subscriber->append_conf(
	'postgresql.conf', q{
yb_subscription_apply_batch_max_txns = 50
yb_subscription_apply_batch_max_delay_ms = 2000
});
if ($node_subscriber->safe_psql('postgres',
		"SELECT coalesce(current_setting('yb_subscription_apply_batch_max_txns', true), '')")
	ne '50')
{
	plan skip_all => 'cannot set the batching settings on the subscriber';
}

my $sub = 'tap_sub_stress';

sub sub_query
{
	my ($sql) = @_;
	return $node_subscriber->safe_psql('postgres', $sql);
}

sub worker_pid
{
	return sub_query(
		"SELECT pid FROM pg_stat_subscription WHERE subname = '$sub' AND relid IS NULL");
}

my @tables = (
	[ 't_pk',   'id int PRIMARY KEY, v int', 'id, v' ],
	[ 't_idx',  'id int PRIMARY KEY, u int UNIQUE, k int, v text', 'id, u, k, v' ],
	[ 't_full', 'id int PRIMARY KEY, v int', 'id, v' ],
	[ 't_chk',  'id int PRIMARY KEY, v int CHECK (v >= 0)', 'id, v' ],
	[ 't_gen',  'id int PRIMARY KEY, a int, b int GENERATED ALWAYS AS (a * 2) STORED', 'id, a' ],
);

for my $t (@tables)
{
	my ($name, $cols) = @$t;
	$node_publisher->safe_psql('postgres', "CREATE TABLE $name ($cols)");
	$node_subscriber->safe_psql('postgres', "CREATE TABLE $name ($cols)");
}
# The subscriber's own column tells local transactions apart; batches make
# fewer of them than there are remote transactions.
sub_query('ALTER TABLE t_pk ADD COLUMN local_xact timestamptz DEFAULT now()');
sub_query('CREATE INDEX t_idx_k ON t_idx (k)');
$node_publisher->safe_psql('postgres', 'CREATE INDEX t_idx_k ON t_idx (k)');
$node_publisher->safe_psql('postgres', 'ALTER TABLE t_full REPLICA IDENTITY FULL');
# TestPgSubscriptionTapBatchFull makes FULL the publisher's default identity.
# An UPDATE or DELETE is refused when the identity holds a generated column the
# publication doesn't publish, so t_gen keeps its primary key as identity.
$node_publisher->safe_psql('postgres', 'ALTER TABLE t_gen REPLICA IDENTITY DEFAULT');
$node_publisher->safe_psql('postgres',
	'CREATE PUBLICATION tap_pub_stress FOR TABLE ' . join(', ', map { $_->[0] } @tables));

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
$node_subscriber->safe_psql('postgres', qq{
	CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_stress WITH (copy_data = false);
});
$node_publisher->wait_for_catchup($sub);

# A remote transaction of 1 to 6 random changes, or now and then a large one.
srand(20261129);
my $next_u = 1000;
sub random_change
{
	my $id = 1 + int(rand(60));
	my $op = rand();
	my $t = int(rand(5));
	if ($t == 0)
	{
		return $op < 0.4
		  ? "INSERT INTO t_pk VALUES ($id, 0) ON CONFLICT (id) DO UPDATE SET v = t_pk.v + 1;"
		  : $op < 0.8 ? "UPDATE t_pk SET v = v + 1 WHERE id = $id;"
		  : "DELETE FROM t_pk WHERE id = $id;";
	}
	if ($t == 1)
	{
		my $u = $next_u++;
		return $op < 0.35
		  ? "INSERT INTO t_idx VALUES ($id, $u, $id % 7, 'i') ON CONFLICT (id) DO UPDATE SET u = $u, k = t_idx.k + 1;"
		  : $op < 0.6 ? "UPDATE t_idx SET k = k + 1, v = v || 'u' WHERE id = $id;"
		  : $op < 0.8 ? "UPDATE t_idx SET u = $u WHERE id = $id;"
		  : "DELETE FROM t_idx WHERE id = $id;";
	}
	if ($t == 2)
	{
		return $op < 0.4
		  ? "INSERT INTO t_full VALUES ($id, 0) ON CONFLICT (id) DO UPDATE SET v = t_full.v + 1;"
		  : $op < 0.8 ? "UPDATE t_full SET v = v + 1 WHERE id = $id;"
		  : "DELETE FROM t_full WHERE id = $id;";
	}
	if ($t == 3)
	{
		return $op < 0.5
		  ? "INSERT INTO t_chk VALUES ($id, 1) ON CONFLICT (id) DO UPDATE SET v = t_chk.v + 1;"
		  : "UPDATE t_chk SET v = v + 2 WHERE id = $id;";
	}
	return $op < 0.5
	  ? "INSERT INTO t_gen VALUES ($id, 1) ON CONFLICT (id) DO UPDATE SET a = t_gen.a + 1;"
	  : "UPDATE t_gen SET a = a + 3 WHERE id = $id;";
}

sub workload
{
	my ($txns) = @_;
	my $sql = '';
	for (1 .. $txns)
	{
		if (rand() < 0.02)
		{
			$sql .= "UPDATE t_idx SET k = k + 1;\nUPDATE t_pk SET v = v + 1;\n";
			next;
		}
		$sql .= "BEGIN;\n";
		$sql .= random_change() . "\n" for 1 .. 1 + int(rand(6));
		$sql .= "COMMIT;\n";
	}
	return $sql;
}

sub check_tables
{
	my ($what) = @_;
	for my $t (@tables)
	{
		my ($name, undef, $cols) = @$t;
		my $q = "SELECT coalesce(string_agg(row($cols)::text, ',' ORDER BY id), '') FROM $name";
		is(sub_query($q), $node_publisher->safe_psql('postgres', $q),
			"$what: $name matches the publisher");
	}
	is( sub_query(q{
			SET enable_seqscan = off;
			SET yb_enable_bitmapscan = off;
			SELECT coalesce(string_agg(id || ':' || k, ',' ORDER BY id), '')
			  FROM t_idx WHERE k >= -1000000}),
		sub_query("SELECT coalesce(string_agg(id || ':' || k, ',' ORDER BY id), '') FROM t_idx"),
		"$what: t_idx's index on k matches the table");
	is( sub_query(q{
			SET enable_seqscan = off;
			SET yb_enable_bitmapscan = off;
			SELECT coalesce(string_agg(id || ':' || u, ',' ORDER BY id), '')
			  FROM t_idx WHERE u >= -1000000}),
		sub_query("SELECT coalesce(string_agg(id || ':' || u, ',' ORDER BY id), '') FROM t_idx"),
		"$what: t_idx's unique index matches the table");
}

# 1. A backlog: built with the subscription disabled, drained in batches.
sub_query("ALTER SUBSCRIPTION $sub DISABLE");
$node_publisher->safe_psql('postgres', workload(400));
sub_query("ALTER SUBSCRIPTION $sub ENABLE");
$node_publisher->wait_for_catchup($sub);
check_tables('backlog');

# 2. Live: transactions committed while the worker applies them.
my $live = workload(400);
my @chunks = split /(?<=COMMIT;\n)/, $live;
while (@chunks)
{
	$node_publisher->safe_psql('postgres', join('', splice(@chunks, 0, 40)));
}
$node_publisher->wait_for_catchup($sub);
check_tables('live');

# 3. The worker killed three times while it drains a backlog: every remote
# transaction must still be applied exactly once.
sub_query("ALTER SUBSCRIPTION $sub DISABLE");
$node_publisher->safe_psql('postgres', workload(1500));
sub_query("ALTER SUBSCRIPTION $sub ENABLE");
for (1 .. 3)
{
	sleep(1);
	sub_query("SELECT pg_terminate_backend(pid) FROM pg_stat_subscription "
		  . "WHERE subname = '$sub' AND relid IS NULL AND pid IS NOT NULL");
}
$node_publisher->wait_for_catchup($sub);
check_tables('killed while draining');

cmp_ok(sub_query('SELECT count(DISTINCT local_xact) FROM t_pk'),
	'<', sub_query('SELECT count(*) FROM t_pk'),
	't_pk rows were applied in batches');

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");

done_testing();
