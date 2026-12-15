# Copyright (c) YugabyteDB, Inc.

# Pull mode (yb_subscription_pull_mode) with large batches.  A poll ends a
# batch, and a lookahead for batched lookups sees only what that poll returned,
# so a poll smaller than a batch, one larger, and batches smaller than a poll
# must each apply a backlog once, in order, in batches of many remote
# transactions, without a batch failing and being applied again.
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
	plan skip_all => 'pull mode needs a YugabyteDB publisher';
}
if ($node_subscriber->safe_psql('postgres',
		"SELECT coalesce(current_setting('yb_subscription_pull_mode', true), 'missing')")
	eq 'missing')
{
	plan skip_all => 'subscriber was not built with yb_subscription_pull_mode';
}

$node_publisher->append_conf('postgresql.conf',
	'yb_enable_replication_slot_query_api = on');
$node_publisher->reload;
$node_subscriber->append_conf('postgresql.conf', q{
yb_subscription_pull_mode = on
yb_subscription_pull_interval_ms = 200
yb_subscription_apply_batch_max_delay_ms = 20000
yb_subscription_apply_batch_max_bytes = 64MB
yb_subscription_apply_prefetch_max_rows = 65536
});
$node_subscriber->reload;

my $sub = 'tap_sub_pull_batch';

$node_publisher->safe_psql('postgres', q{
	CREATE TABLE tab_pb (a int PRIMARY KEY, k int, v text);
	CREATE INDEX ON tab_pb (k);
	CREATE PUBLICATION tap_pub_pull_batch FOR TABLE tab_pb;
});
# now() is the start of the local transaction, so it tells batches apart.
$node_subscriber->safe_psql('postgres', q{
	CREATE TABLE tab_pb (a int PRIMARY KEY, k int, v text,
						 local_xact timestamptz DEFAULT now());
	CREATE INDEX ON tab_pb (k);
});

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
$node_subscriber->safe_psql('postgres', qq{
	CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_pull_batch WITH (copy_data = false, enabled = false);
});

sub contents
{
	my ($node) = @_;
	return $node->safe_psql('postgres',
		"SELECT count(*) || ' ' || coalesce(md5(string_agg(a || ':' || k || ':' || v, ',' ORDER BY a)), '') FROM tab_pb");
}

# The same rows through the secondary index, which apply maintains itself.
sub contents_by_index
{
	return $node_subscriber->safe_psql('postgres', q{
		SET enable_seqscan = off;
		SET yb_enable_bitmapscan = off;
		SELECT count(*) || ' ' || coalesce(md5(string_agg(a || ':' || k || ':' || v, ',' ORDER BY a)), '')
		  FROM tab_pb WHERE k >= -1000000});
}

# Single-statement transactions over $base .. $base + 199: inserts, then updates
# that change the indexed column, then deletes, each key changed several times
# and so across poll boundaries; and one 2000-row transaction.
sub publish_backlog
{
	my ($base) = @_;
	my $sql = '';
	$sql .= "INSERT INTO tab_pb VALUES (" . ($base + $_) . ", $_, 'i');\n" for 0 .. 199;
	for my $round (1 .. 3)
	{
		$sql .= "UPDATE tab_pb SET k = k + 1000, v = 'u$round' WHERE a = "
		  . ($base + $_) . ";\n" for 0 .. 99;
	}
	$sql .= "DELETE FROM tab_pb WHERE a = " . ($base + $_) . ";\n" for 150 .. 199;
	$sql .= "INSERT INTO tab_pb SELECT g, g, 'bulk' FROM generate_series("
	  . ($base + 1000) . ", " . ($base + 2999) . ") g;\n";
	$node_publisher->safe_psql('postgres', $sql);
}
my $remote_xacts = 200 + 300 + 50 + 1;

sub drain
{
	my ($name, $conf, $base, $max_local) = @_;

	$node_subscriber->append_conf('postgresql.conf', $conf);
	$node_subscriber->reload;
	publish_backlog($base);

	my $offset = -s $node_subscriber->logfile;
	$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION $sub ENABLE");
	$node_publisher->wait_for_catchup($sub);

	is(contents($node_subscriber), contents($node_publisher),
		"$name: the backlog is applied");
	is(contents_by_index(), contents($node_subscriber),
		"$name: the secondary index matches the table");
	cmp_ok(
		$node_subscriber->safe_psql('postgres',
			"SELECT count(DISTINCT local_xact) FROM tab_pb WHERE a >= $base AND a < $base + 3000"),
		'<', $max_local,
		"$name: in fewer than $max_local local transactions for $remote_xacts remote ones");

	my $log = slurp_file($node_subscriber->logfile, $offset);
	unlike($log, qr/will apply the transactions after \S+ again/,
		"$name: no batch fails and is applied again");
	my $starts = () = $log =~
	  /logical replication apply worker for subscription "$sub" has started/g;
	is($starts, 1, "$name: one apply worker drains it");

	$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION $sub DISABLE");
	$node_subscriber->poll_query_until('postgres',
		"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = '$sub' AND pid IS NOT NULL")
	  or die "the apply worker did not exit";
}

drain('a poll larger than a batch', q{
yb_subscription_pull_max_changes = 0
yb_subscription_apply_batch_max_txns = 1000
}, 10000, 30);

# A batch ends with its poll, here about eight single-row transactions.
drain('a poll smaller than a batch', q{
yb_subscription_pull_max_changes = 25
yb_subscription_apply_batch_max_txns = 1000
}, 20000, 150);

drain('batches smaller than a poll', q{
yb_subscription_pull_max_changes = 0
yb_subscription_apply_batch_max_txns = 10
}, 30000, 110);

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");

done_testing();
