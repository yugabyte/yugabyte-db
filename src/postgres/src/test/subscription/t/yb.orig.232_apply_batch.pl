# Copyright (c) YugabyteDB, Inc.

# Grouped apply (yb_subscription_apply_batch_max_txns): remote transactions
# that are already queued are applied in one local transaction and committed
# once.  A group that fails, or that the worker dies in, is applied again in
# groups that double from one transaction, exactly once, and nothing in an open
# group is confirmed to the publisher.
#
# A backlog is made without restarting the worker, which would put it back in
# its warm-up: a trigger on the subscriber sleeps on a marked
# row, and everything the publisher commits meanwhile is queued behind it.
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

# A long delay limit, so that a group stays open across a sleeping row; a short
# status interval, so that the worker confirms while one is open.
my $max_txns = 20;
$node_subscriber->append_conf(
	'postgresql.conf', qq{
yb_subscription_apply_batch_max_txns = $max_txns
yb_subscription_apply_batch_max_delay_ms = 20000
wal_receiver_status_interval = 1s
});
if ($node_subscriber->safe_psql('postgres',
		"SELECT coalesce(current_setting('yb_subscription_apply_batch_max_txns', true), '')"
		  . " || '/' || current_setting('wal_receiver_status_interval')")
	ne "$max_txns/1s")
{
	plan skip_all => 'cannot set the grouping limits on the subscriber';
}

my $sub = 'tap_sub_batch';

# One statement, and so one transaction, per row.
sub publish
{
	my (@rows) = @_;
	$node_publisher->safe_psql('postgres',
		join('', map { "INSERT INTO tab_batch VALUES ($_->[0], '$_->[1]');\n" } @rows));
}

# Take the worker past its warm-up.
sub warm_up
{
	$node_publisher->safe_psql('postgres',
		"INSERT INTO tab_warm DEFAULT VALUES;\n" x $max_txns);
	$node_publisher->wait_for_catchup($sub);
}

sub count_rows
{
	my ($lo, $hi) = @_;
	return $node_subscriber->safe_psql('postgres',
		"SELECT count(*) FROM tab_batch WHERE a BETWEEN $lo AND $hi");
}

$node_publisher->safe_psql('postgres', q{
	CREATE TABLE tab_batch (a int PRIMARY KEY, b text);
	CREATE TABLE tab_warm (a serial PRIMARY KEY);
	CREATE TABLE tab_order (a int PRIMARY KEY, n int);
	INSERT INTO tab_order SELECT g, 0 FROM generate_series(1, 10) g;
	CREATE PUBLICATION tap_pub_batch FOR TABLE tab_batch, tab_warm, tab_order;
});

# now() is the start of the local transaction, so it tells groups apart.
$node_subscriber->safe_psql('postgres', q{
	CREATE TABLE tab_batch (a int PRIMARY KEY, b text,
							local_xact timestamptz DEFAULT now());
	CREATE TABLE tab_warm (a serial PRIMARY KEY);
	CREATE TABLE tab_order (a int PRIMARY KEY, n int);
	INSERT INTO tab_order SELECT g, 0 FROM generate_series(1, 10) g;
	CREATE FUNCTION tab_batch_sleep() RETURNS trigger LANGUAGE plpgsql AS $$
	BEGIN
		IF NEW.b LIKE 'sleep %' THEN
			PERFORM pg_sleep(substr(NEW.b, 7)::float8);
		END IF;
		RETURN NEW;
	END $$;
	CREATE TRIGGER tab_batch_sleep BEFORE INSERT ON tab_batch
	  FOR EACH ROW EXECUTE FUNCTION tab_batch_sleep();
	ALTER TABLE tab_batch ENABLE ALWAYS TRIGGER tab_batch_sleep;
});

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
$node_subscriber->safe_psql('postgres', qq{
	CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_batch WITH (copy_data = false);
});
warm_up();

# A backlog of 100 transactions is committed in a handful of local ones.
publish([ 1000, 'sleep 2' ], map { [ $_, 'x' ] } 1 .. 100);
$node_publisher->wait_for_catchup($sub);
is(count_rows(1, 1000), '101', 'a backlog of single-row transactions is applied');
cmp_ok(
	$node_subscriber->safe_psql('postgres',
		"SELECT count(DISTINCT local_xact) FROM tab_batch WHERE a BETWEEN 1 AND 1000"),
	'<', 50, 'in far fewer local transactions than remote ones');

# Every transaction of a group writes the same rows.  Each write must land after
# the one before it: an earlier remote transaction's write that overtakes a
# later one leaves a row behind.  A group does not flush at each remote commit,
# so it is the second write to a buffered row that sends the first.  A
# one-node subscriber did not reorder writes even when sent without waiting;
# replicated tablets did, which the drain benchmark's end-of-run check catches
# on its RF3 subscriber.
warm_up();
$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_batch VALUES (2000, 'sleep 2');\n"
	  . "UPDATE tab_order SET n = n + 1;\n" x 300);
$node_publisher->wait_for_catchup($sub);
is( $node_subscriber->safe_psql('postgres',
		"SELECT count(*) FILTER (WHERE n = 300) FROM tab_order"),
	'10', 'repeated writes to the same rows across a group apply in order');

# A conflict in the middle of a group.  The group is rolled back and the worker
# restarts, with groups that double from one transaction: those before the
# conflict commit, and the conflicting one ends up applied alone, which reports
# it with its own finish LSN; the rest wait behind it.
warm_up();
$node_subscriber->safe_psql('postgres', "INSERT INTO tab_batch VALUES (215, 'local')");
my $offset = -s $node_subscriber->logfile;
publish([ 200, 'sleep 2' ], map { [ $_, 'x' ] } 201 .. 230);
my $conflict_msg =
  qr/duplicate key value violates unique constraint "tab_batch_pkey".*\n(?:.*DETAIL:.*\n)?.*CONTEXT:.* during message type "(?:INSERT|COMMIT)"(?: for replication target relation "public.tab_batch")? in transaction \d+, finished at ([[:xdigit:]]+\/[[:xdigit:]]+)/m;
$node_subscriber->wait_for_log(qr/again, in batches from one transaction/, $offset);
$node_subscriber->wait_for_log($conflict_msg, $offset);
is( $node_subscriber->safe_psql('postgres',
		"SELECT count(*) FILTER (WHERE a < 215) || '/' || count(*) FILTER (WHERE a > 215) "
		  . "FROM tab_batch WHERE a BETWEEN 200 AND 230"),
	'15/0', 'transactions before the conflict are applied, later ones are not');

# Skipping the reported LSN removes exactly the conflicting transaction.
$node_subscriber->log_content($offset) =~ $conflict_msg
  or die "could not get the error LSN";
my $lsn = $1;
$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION $sub SKIP (lsn = '$lsn')");
$node_publisher->wait_for_catchup($sub);
is( $node_subscriber->safe_psql('postgres',
		"SELECT count(*) || '/' || max(b) FILTER (WHERE a = 215) "
		  . "FROM tab_batch WHERE a BETWEEN 200 AND 230"),
	'31/local', 'the LSN it reported is that of the conflicting transaction');

# The worker dies with a group open, after confirming to the publisher while it
# was open: 300 sleeps past the status interval, and 303 is still sleeping when
# the worker is terminated.  Had the confirmation covered 300 to 302, the
# publisher would not send them again.
warm_up();
publish([ 300, 'sleep 1.5' ], [ 301, 'x' ], [ 302, 'x' ], [ 303, 'sleep 8' ], [ 304, 'x' ]);
sleep(5);
is( $node_subscriber->safe_psql('postgres',
		"SELECT count(*) FROM (SELECT pg_terminate_backend(pid) FROM pg_stat_subscription "
		  . "WHERE subname = '$sub' AND relid IS NULL AND pid IS NOT NULL) t"),
	'1', 'the apply worker is terminated');
is(count_rows(300, 304), '0', 'nothing of the open group was committed');
$node_publisher->wait_for_catchup($sub);
is(count_rows(300, 304), '5',
	'every transaction of the group is applied after the restart');

# A group only holds transactions committed within the commit spread of its
# first, since its writes may carry a later one's source time.  401 and 402
# commit 1 s apart and so start groups of their own; 403 to 406 join 402's.
# The sleep stays under the publisher's wal_sender_timeout, which would
# restart the worker into its warm-up.
$node_subscriber->append_conf('postgresql.conf',
	'yb_subscription_apply_batch_max_commit_spread_ms = 500');
SKIP:
{
	skip 'cannot set the commit spread on the subscriber', 2
	  if $node_subscriber->safe_psql('postgres',
		'SHOW yb_subscription_apply_batch_max_commit_spread_ms') ne '500ms';
	warm_up();
	publish([ 400, 'sleep 3' ]);
	sleep(1);
	publish([ 401, 'x' ]);
	sleep(1);
	publish([ 402, 'x' ], [ 403, 'x' ], [ 404, 'x' ], [ 405, 'x' ], [ 406, 'x' ]);
	$node_publisher->wait_for_catchup($sub);
	is(count_rows(400, 406), '7', 'transactions committed apart are applied');
	is( $node_subscriber->safe_psql('postgres',
			"SELECT count(DISTINCT local_xact) FROM tab_batch WHERE a BETWEEN 400 AND 406"),
		'3', 'a group does not span more than the commit spread');
}

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");

done_testing();
