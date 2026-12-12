# Copyright (c) YugabyteDB, Inc.

# What ends an apply batch: each limit (transactions, bytes, age), turning
# grouping or buffering off, a schema change from the publisher, a breaking
# catalog change on the subscriber, and what does not: an ANALYZE on the
# subscriber, which auto-analyze runs every few seconds on replicated tables.
#
# Each case queues single-row transactions behind a gate row whose trigger on
# the subscriber sleeps; the subscriber's own column local_xact defaults to
# now(), the start of the local transaction, so the number of distinct values
# is the number of local transactions the case's rows were applied in.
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

my $max_txns = 20;
$node_subscriber->append_conf(
	'postgresql.conf', qq{
yb_subscription_apply_batch_max_txns = $max_txns
yb_subscription_apply_batch_max_delay_ms = 20000
yb_subscription_apply_batch_max_bytes = 4MB
});
if ($node_subscriber->safe_psql('postgres',
		"SELECT coalesce(current_setting('yb_subscription_apply_batch_max_txns', true), '')")
	ne $max_txns)
{
	plan skip_all => 'cannot set the batching limits on the subscriber';
}

my $sub = 'tap_sub_bounds';
my $yb_publisher =
  $node_publisher->safe_psql('postgres', 'SELECT version()') =~ /-YB-/;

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

sub wait_until
{
	my ($cond, $secs) = @_;
	my $deadline = time() + $secs;
	while (time() < $deadline)
	{
		return 1 if $cond->();
		sleep(0.5);
	}
	return 0;
}

# Set subscriber GUCs and wait until the worker would see them.
sub set_conf
{
	my ($conf) = @_;
	$node_subscriber->append_conf('postgresql.conf', $conf);
	sleep(1);
}

# Take the worker past its warm-up.
sub warm_up
{
	$node_publisher->safe_psql('postgres',
		"INSERT INTO tab_warm DEFAULT VALUES;\n" x ($max_txns + 1));
	$node_publisher->wait_for_catchup($sub);
}

# Wait until the worker sleeps in the gate trigger, with its batch open.
sub wait_in_gate
{
	wait_until(
		sub {
			my $pid = worker_pid();
			return $pid ne ''
			  && sub_query("SELECT count(*) FROM pg_stat_activity WHERE pid = $pid"
				  . " AND wait_event = 'PgSleep'") eq '1';
		},
		60) or die 'the apply worker did not reach the gate';
}

# Rows $lo .. $hi, one transaction each, after a gate row $lo - 1 that sleeps
# $secs on the subscriber; $during runs on the subscriber while it sleeps.
# Returns the number of local transactions rows $lo - 1 .. $hi were applied in.
sub batches_for
{
	my ($lo, $hi, %opt) = @_;
	my $secs = $opt{secs} // 3;
	my $payload = $opt{payload} // "'x'";
	warm_up();
	my $pid = worker_pid();
	$node_publisher->safe_psql('postgres',
		"INSERT INTO tab VALUES (" . ($lo - 1) . ", 'sleep $secs');\n"
		  . join('', map { "INSERT INTO tab VALUES ($_, $payload);\n" } $lo .. $hi));
	if ($opt{during})
	{
		wait_in_gate();
		$opt{during}->();
	}
	$node_publisher->wait_for_catchup($sub);
	is(sub_query("SELECT count(*) FROM tab WHERE a BETWEEN " . ($lo - 1) . " AND $hi"),
		$hi - $lo + 2, "$opt{name}: every row is applied");
	is(worker_pid(), $pid, "$opt{name}: without a worker restart")
	  unless $opt{restart_ok};
	return sub_query("SELECT count(DISTINCT local_xact) FROM tab WHERE a BETWEEN "
		  . ($lo - 1) . " AND $hi");
}

$node_publisher->safe_psql('postgres', q{
	CREATE TABLE tab (a int PRIMARY KEY, b text);
	CREATE TABLE tab_warm (a serial PRIMARY KEY);
	CREATE PUBLICATION tap_pub_bounds FOR TABLE tab, tab_warm;
});
$node_subscriber->safe_psql('postgres', q{
	CREATE TABLE tab (a int PRIMARY KEY, b text, local_xact timestamptz DEFAULT now());
	CREATE TABLE tab_warm (a serial PRIMARY KEY);
	CREATE TABLE tab_other (a int PRIMARY KEY);
	CREATE FUNCTION tab_sleep() RETURNS trigger LANGUAGE plpgsql AS $$
	BEGIN
		IF NEW.b LIKE 'sleep %' THEN
			PERFORM pg_sleep(substr(NEW.b, 7)::float8);
		END IF;
		RETURN NEW;
	END $$;
	CREATE TRIGGER tab_sleep BEFORE INSERT ON tab
	  FOR EACH ROW EXECUTE FUNCTION tab_sleep();
	ALTER TABLE tab ENABLE ALWAYS TRIGGER tab_sleep;
});

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
$node_subscriber->safe_psql('postgres', qq{
	CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_bounds WITH (copy_data = false);
});
$node_publisher->wait_for_catchup($sub);

# Without a bound in the way, the gate and the 20 rows queued behind it share
# one or two local transactions.
my $n = batches_for(101, 119, name => 'baseline');
cmp_ok($n, '<=', 2, "baseline: 20 transactions in at most 2 local ones ($n)");

# yb_subscription_apply_batch_max_txns caps a batch.
set_conf('yb_subscription_apply_batch_max_txns = 5');
$n = batches_for(201, 219, name => 'max_txns 5');
cmp_ok($n, '>=', 4, "max_txns 5: 20 transactions in at least 4 local ones ($n)");
cmp_ok($n, '<=', 6, "max_txns 5: and at most 6 ($n)");
set_conf("yb_subscription_apply_batch_max_txns = $max_txns");

# yb_subscription_apply_batch_max_txns = 1 turns grouping off.
set_conf('yb_subscription_apply_batch_max_txns = 1');
$n = batches_for(301, 309, name => 'max_txns 1');
is($n, '10', 'max_txns 1: each transaction in its own local one');
set_conf("yb_subscription_apply_batch_max_txns = $max_txns");

# yb_subscription_apply_batch_max_bytes caps a batch by protocol bytes.
set_conf('yb_subscription_apply_batch_max_bytes = 64kB');
$n = batches_for(401, 419, name => 'max_bytes 64kB', payload => "repeat('y', 10000)");
cmp_ok($n, '>=', 3, "max_bytes 64kB: 10kB transactions in at least 3 local ones ($n)");
cmp_ok($n, '<', 20, "max_bytes 64kB: but still grouped ($n)");
set_conf('yb_subscription_apply_batch_max_bytes = 4MB');

# yb_subscription_apply_batch_max_delay_ms caps a batch's age: the gate takes
# 3 s, past a 1 s limit, so it commits alone and the rest share a batch.
set_conf('yb_subscription_apply_batch_max_delay_ms = 1000');
$n = batches_for(501, 519, name => 'max_delay 1s');
cmp_ok($n, '>=', 2, "max_delay 1s: the gate's transaction commits on its own ($n)");
cmp_ok($n, '<=', 3, "max_delay 1s: and the rest are grouped ($n)");
set_conf('yb_subscription_apply_batch_max_delay_ms = 20000');

# yb_subscription_apply_buffer_writes off turns buffering, and so grouping, off.
set_conf('yb_subscription_apply_buffer_writes = off');
$n = batches_for(601, 609, name => 'buffer_writes off');
is($n, '10', 'buffer_writes off: each transaction in its own local one');
set_conf('yb_subscription_apply_buffer_writes = on');

# An ANALYZE on the subscriber moves the catalog version, but is not a breaking
# change: the open batch takes the transactions queued behind the gate.
$n = batches_for(701, 719, name => 'ANALYZE',
	during => sub { sub_query('ANALYZE tab'); });
is($n, '1', 'an ANALYZE on the subscriber does not end the batch');

# A breaking catalog change on the subscriber (a REVOKE) does end it: the next
# remote transaction starts a local one with fresh catalog caches.
$n = batches_for(801, 819, name => 'REVOKE', restart_ok => 1,
	during => sub { sub_query('REVOKE SELECT ON tab_other FROM PUBLIC'); });
cmp_ok($n, '>=', 2, "a breaking catalog change on the subscriber ends the batch ($n)");

# A schema change on the publisher sends a RELATION message, which ends the
# batch; the rows after it carry the new column.
warm_up();
sub_query('ALTER TABLE tab ADD COLUMN c int');
$node_publisher->safe_psql('postgres', q{
	INSERT INTO tab VALUES (900, 'sleep 2');
	INSERT INTO tab VALUES (901, 'before');
	ALTER TABLE tab ADD COLUMN c int;
	INSERT INTO tab VALUES (902, 'after', 2);
	UPDATE tab SET c = 1 WHERE a = 901;
});
$node_publisher->wait_for_catchup($sub);
is( sub_query("SELECT string_agg(a || ':' || b || ':' || coalesce(c::text, '-'), ',' ORDER BY a)"
		  . " FROM tab WHERE a BETWEEN 901 AND 902"),
	'901:before:1,902:after:2',
	'a publisher schema change inside a backlog is applied in order');

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");

done_testing();
