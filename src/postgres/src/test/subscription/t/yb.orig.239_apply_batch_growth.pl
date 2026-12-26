# Copyright (c) YugabyteDB, Inc.

# After a restart an apply worker's batches start at one remote transaction and
# double up to yb_subscription_apply_batch_max_txns, instead of applying that
# many one at a time first.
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

$node_publisher->safe_psql('postgres', q{
	CREATE TABLE tab_gate (a int PRIMARY KEY);
	CREATE TABLE tab_seq (id int PRIMARY KEY);
	CREATE PUBLICATION tap_pub_batch_growth FOR TABLE tab_gate, tab_seq;
});
# tab_seq's subscriber-only column defaults to now(), the start of the local
# transaction, so its rows group by the batch that applied them.
$node_subscriber->safe_psql('postgres', q{
	CREATE TABLE tab_gate (a int PRIMARY KEY);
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

# A backlog built with the subscription disabled is applied after the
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

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");

done_testing();
