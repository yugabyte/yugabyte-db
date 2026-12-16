# Copyright (c) YugabyteDB, Inc.

# Buffered apply (yb_subscription_apply_buffer_writes): the writes of a remote
# transaction leave in one flush at commit.  A flush reports an error away from
# the change that caused it, so a buffered transaction that fails is applied
# again without buffering by the next worker, and only that attempt is reported:
# with the upstream context, counted, and acted on by disable_on_error and SKIP.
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

if ($node_subscriber->safe_psql('postgres',
		"SELECT coalesce(current_setting('yb_subscription_apply_buffer_writes', true), 'missing')")
	ne 'on')
{
	plan skip_all => 'yb_subscription_apply_buffer_writes is not on';
}

my $sub = 'tap_sub_buf';
my $retry_msg = qr/will apply the transaction finishing at [[:xdigit:]]+\/[[:xdigit:]]+ again without buffering/;
my $conflict_msg =
  qr/duplicate key value violates unique constraint "tab_buf_pkey".*\n(?:.*DETAIL:.*\n)?.*CONTEXT:.* during message type "INSERT" for replication target relation "public.tab_buf" in transaction \d+, finished at ([[:xdigit:]]+\/[[:xdigit:]]+)/m;

sub contents
{
	return $node_subscriber->safe_psql('postgres',
		"SELECT coalesce(string_agg(a || '/' || b, ',' ORDER BY a), '') FROM tab_buf");
}

# Write RPCs the subscriber's tablets have served, from the tserver's metrics
# page; undef if it cannot be read.  An unbuffered row costs one, a buffered
# transaction one per tablet it touches.
my ($sub_host) = $node_subscriber->connstr =~ /host=(\S+)/;
sub tablet_writes
{
	my $res = HTTP::Tiny->new(timeout => 10)
	  ->get("http://$sub_host:9000/prometheus-metrics");
	return undef unless $res->{success};
	my $n = 0;
	$n += $1
	  while $res->{content} =~
	  /^handler_latency_yb_tserver_TabletServerService_Write_count\{[^}]*\} (\d+)/mg;
	return $n;
}

# One remote transaction per local one, so that this test is about buffering
# alone; yb.orig.232_apply_batch.pl covers groups.
$node_subscriber->append_conf('postgresql.conf',
	'yb_subscription_apply_batch_max_txns = 1');
my $serial_xacts = $node_subscriber->safe_psql('postgres',
	'SHOW yb_subscription_apply_batch_max_txns');

# A worker applies its first transaction unbuffered, and does not group the
# next ones; get them out of the way.
sub warm_up
{
	$node_publisher->safe_psql('postgres',
		"INSERT INTO tab_warm DEFAULT VALUES;\n" x $serial_xacts);
	$node_publisher->wait_for_catchup($sub);
}

$node_publisher->safe_psql('postgres', q{
	CREATE TABLE tab_buf (a int PRIMARY KEY, b text);
	CREATE TABLE tab_warm (a serial PRIMARY KEY);
	CREATE PUBLICATION tap_pub_buf FOR TABLE tab_buf, tab_warm;
});
$node_subscriber->safe_psql('postgres', q{
	CREATE TABLE tab_buf (a int PRIMARY KEY, b text);
	CREATE TABLE tab_warm (a serial PRIMARY KEY);
});

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
$node_subscriber->safe_psql('postgres', qq{
	CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_buf WITH (copy_data = false);
});
warm_up();

# The rows of one transaction leave together, not one write RPC each.
my $writes = tablet_writes();
$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_buf SELECT g, 'bulk' FROM generate_series(1001, 3000) g");
$node_publisher->wait_for_catchup($sub);
is($node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_buf"),
	'2000', 'a 2000-row transaction is applied');
SKIP:
{
	skip 'cannot read the subscriber tserver metrics', 1 unless defined $writes;
	cmp_ok(tablet_writes() - $writes, '<', 200, 'in far fewer than 2000 write RPCs');
}
$node_publisher->safe_psql('postgres', "DELETE FROM tab_buf");
$node_publisher->wait_for_catchup($sub);

$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_buf SELECT g, 'r' || g FROM generate_series(1, 5) g");
$node_publisher->wait_for_catchup($sub);
is(contents(), '1/r1,2/r2,3/r3,4/r4,5/r5', 'a multi-row transaction is applied');

# Later writes to a row written earlier in the same transaction.
$node_publisher->safe_psql('postgres', q{
	BEGIN;
	INSERT INTO tab_buf VALUES (6, 'new');
	UPDATE tab_buf SET b = 'once' WHERE a = 6;
	UPDATE tab_buf SET b = 'twice' WHERE a = 6;
	DELETE FROM tab_buf WHERE a = 1;
	INSERT INTO tab_buf VALUES (1, 'again');
	DELETE FROM tab_buf WHERE a = 2;
	COMMIT;
});
$node_publisher->wait_for_catchup($sub);
is(contents(), '1/again,3/r3,4/r4,5/r5,6/twice',
	'repeated writes to one row apply in order');

# A conflict in the middle of a transaction.  The buffered attempt is dropped
# and the unbuffered one reports the change and the finish LSN.
$node_subscriber->safe_psql('postgres', "INSERT INTO tab_buf VALUES (11, 'local')");
my $errors_before = $node_subscriber->safe_psql('postgres',
	"SELECT apply_error_count FROM pg_stat_subscription_stats WHERE subname = '$sub'");
my $offset = -s $node_subscriber->logfile;
$node_publisher->safe_psql('postgres', q{
	BEGIN;
	INSERT INTO tab_buf VALUES (10, 'x');
	INSERT INTO tab_buf VALUES (11, 'x');
	INSERT INTO tab_buf VALUES (12, 'x');
	COMMIT;
});
$node_subscriber->wait_for_log($retry_msg, $offset);
$node_subscriber->wait_for_log($conflict_msg, $offset);
my $log = $node_subscriber->log_content($offset);
$log =~ $conflict_msg or die "could not get the error LSN";
my $lsn = $1;
ok(index($log, 'again without buffering') < index($log, 'duplicate key value'),
	'the conflict is reported by the unbuffered attempt, after the buffered one');
is($node_subscriber->safe_psql('postgres',
		"SELECT subenabled FROM pg_subscription WHERE subname = '$sub'"),
	't', 'the subscription stays enabled');
ok($node_subscriber->poll_query_until('postgres',
		"SELECT apply_error_count > $errors_before FROM pg_stat_subscription_stats WHERE subname = '$sub'"),
	'the unbuffered failure is counted');

$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION $sub SKIP (lsn = '$lsn')");
$node_subscriber->poll_query_until('postgres',
	"SELECT subskiplsn = '0/0' FROM pg_subscription WHERE subname = '$sub'")
  or die "the transaction was not skipped";
$node_publisher->safe_psql('postgres', "INSERT INTO tab_buf VALUES (13, 'after')");
$node_publisher->wait_for_catchup($sub);
is(contents(), '1/again,3/r3,4/r4,5/r5,6/twice,11/local,13/after',
	'SKIP drops the whole transaction and apply resumes');

# disable_on_error acts on the unbuffered failure, not on the buffered one.
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION $sub SET (disable_on_error = true)");
$node_subscriber->safe_psql('postgres', "INSERT INTO tab_buf VALUES (21, 'local')");
warm_up();
$offset = -s $node_subscriber->logfile;
$node_publisher->safe_psql('postgres', q{
	BEGIN;
	INSERT INTO tab_buf VALUES (20, 'y');
	INSERT INTO tab_buf VALUES (21, 'y');
	COMMIT;
});
$node_subscriber->poll_query_until('postgres',
	"SELECT NOT subenabled FROM pg_subscription WHERE subname = '$sub'")
  or die "the subscription was not disabled";
$log = $node_subscriber->log_content($offset);
like($log, $retry_msg, 'the buffered attempt did not disable the subscription');
like($log, $conflict_msg, 'the unbuffered attempt reported the conflict and disabled it');

$node_subscriber->safe_psql('postgres', "DELETE FROM tab_buf WHERE a = 21");
$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION $sub ENABLE");
$node_publisher->wait_for_catchup($sub);
is(contents(), '1/again,3/r3,4/r4,5/r5,6/twice,11/local,13/after,20/y,21/y',
	'the transaction applies once the conflict is gone');

# With the setting off nothing is buffered.
$node_subscriber->append_conf('postgresql.conf',
	'yb_subscription_apply_buffer_writes = off');
SKIP:
{
	skip 'cannot change the subscriber configuration', 1
	  if $node_subscriber->safe_psql('postgres',
		'SHOW yb_subscription_apply_buffer_writes') ne 'off';
	skip 'cannot read the subscriber tserver metrics', 1 unless defined $writes;
	warm_up();
	$writes = tablet_writes();
	$node_publisher->safe_psql('postgres',
		"INSERT INTO tab_buf SELECT g, 'off' FROM generate_series(1001, 3000) g");
	$node_publisher->wait_for_catchup($sub);
	cmp_ok(tablet_writes() - $writes, '>=', 2000,
		'each row is its own write RPC when the setting is off');
}

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");

done_testing();
