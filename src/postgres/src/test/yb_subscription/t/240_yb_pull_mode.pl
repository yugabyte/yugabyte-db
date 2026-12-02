# Copyright (c) YugabyteDB, Inc.

# Pull mode (yb_subscription_pull_mode): the apply worker polls its slot with
# pg_logical_slot_peek_binary_changes over an ordinary connection, so the
# publisher runs no walsender for it.  A confirmation is applied with
# pg_logical_slot_get_binary_changes up to the confirmed position, and each poll
# ends with the publisher's safe time, which keeps apply progress moving while
# nothing is replicated.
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

# Both are read by sessions that start after the reload: the publisher's poll
# sessions and the subscriber's apply worker.
$node_publisher->append_conf('postgresql.conf',
	'yb_enable_replication_slot_query_api = on');
$node_publisher->reload;
$node_subscriber->append_conf('postgresql.conf', q{
yb_subscription_pull_mode = on
yb_subscription_pull_interval_ms = 200
});
$node_subscriber->reload;

my $sub = 'tap_sub_pull';

sub contents
{
	return $node_subscriber->safe_psql('postgres',
		"SELECT coalesce(string_agg(a || '/' || b, ',' ORDER BY a), '') FROM tab_pull");
}

sub confirmed_flush
{
	return $node_publisher->safe_psql('postgres',
		"SELECT confirmed_flush_lsn FROM pg_replication_slots WHERE slot_name = '$sub'");
}

sub restart_worker
{
	$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION $sub DISABLE");
	$node_subscriber->poll_query_until('postgres',
		"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = '$sub' AND pid IS NOT NULL")
	  or die "the apply worker did not exit";
	$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION $sub ENABLE");
}

$node_publisher->safe_psql('postgres', q{
	CREATE TABLE tab_pull (a int PRIMARY KEY, b text);
	INSERT INTO tab_pull VALUES (1, 'copied'), (2, 'copied');
	CREATE PUBLICATION tap_pub_pull FOR TABLE tab_pull;
});
$node_subscriber->safe_psql('postgres',
	"CREATE TABLE tab_pull (a int PRIMARY KEY, b text)");

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
$node_subscriber->safe_psql('postgres', qq{
	CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_pull;
});

# The initial copy streams from the table sync worker's own slot as usual; the
# table reaching READY needs the apply worker's progress to pass the sync
# point, which the safe time each poll reports provides with no further
# changes.
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 1 FROM pg_subscription_rel WHERE srsubstate = 'r'")
  or die "the table never became ready";
is(contents(), '1/copied,2/copied', 'initial data is copied');

# The apply worker holds an ordinary session on the publisher, not a walsender.
$node_publisher->poll_query_until('postgres', qq{
	SELECT count(*) = 1 FROM pg_stat_activity
	 WHERE application_name = '$sub' AND backend_type = 'client backend'})
  or die "no poll session from the apply worker";
is($node_publisher->safe_psql('postgres',
		"SELECT count(*) FROM pg_stat_replication WHERE application_name = '$sub'"),
	'0', 'the apply worker uses no walsender');

# Changes are applied, and a wait for catch-up with nothing more to replicate
# completes on the safe time alone.
my $flush_before = confirmed_flush();
$node_publisher->safe_psql('postgres', q{
	INSERT INTO tab_pull VALUES (3, 'new');
	UPDATE tab_pull SET b = 'updated' WHERE a = 1;
	DELETE FROM tab_pull WHERE a = 2;
});
$node_publisher->wait_for_catchup($sub);
is(contents(), '1/updated,3/new', 'insert, update and delete are applied');
$node_publisher->wait_for_catchup($sub);
pass('an idle subscription catches up');

# What was applied is confirmed to the slot.
ok( $node_publisher->poll_query_until('postgres',
		"SELECT confirmed_flush_lsn > '$flush_before' FROM pg_replication_slots WHERE slot_name = '$sub'"),
	'the slot advances past the applied transactions');

# A poll returns at most yb_subscription_pull_max_changes changes; the rest
# follow in later polls.
$node_subscriber->append_conf('postgresql.conf',
	'yb_subscription_pull_max_changes = 5');
$node_subscriber->reload;
restart_worker();
$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_pull VALUES (" . $_ . ", 'batch');\n") for (100 .. 129);
$node_publisher->wait_for_catchup($sub);
is($node_subscriber->safe_psql('postgres',
		"SELECT count(*) FROM tab_pull WHERE b = 'batch'"),
	'30', 'changes beyond one poll\'s limit are applied by later polls');

# Withheld feedback below keeps the resent transactions in every poll; with a
# limit this low they would fill each one and its safe time would never pass
# them.
$node_subscriber->append_conf('postgresql.conf',
	'yb_subscription_pull_max_changes = 10000');
$node_subscriber->reload;

# Applied but not confirmed (feedback withheld, so no get_binary_changes): every
# poll returns those transactions again.  Within one worker the transport drops
# them by LSN; a restarted worker, which has seen nothing, gets them and skips
# them by commit hybrid time rather than applying them twice.
$node_subscriber->safe_psql('postgres',
	"ALTER DATABASE postgres SET yb_test_subscription_skip_feedback = on");
restart_worker();
$flush_before = confirmed_flush();
$node_publisher->safe_psql('postgres', "INSERT INTO tab_pull VALUES (4, 'unconfirmed')");
$node_publisher->wait_for_catchup($sub);
is(confirmed_flush(), $flush_before, 'nothing is confirmed while feedback is withheld');
my $log_offset = -s $node_subscriber->logfile;
restart_worker();
$node_subscriber->wait_for_log(
	qr/logical replication skips transaction at LSN [[:xdigit:]]+\/[[:xdigit:]]+, applied before the worker restarted/,
	$log_offset);
pass('a transaction returned again after a restart is skipped');
$node_publisher->safe_psql('postgres', "INSERT INTO tab_pull VALUES (5, 'after')");
$node_publisher->wait_for_catchup($sub);
is($node_subscriber->safe_psql('postgres',
		"SELECT string_agg(a || '/' || b, ',' ORDER BY a) FROM tab_pull WHERE a IN (4, 5)"),
	'4/unconfirmed,5/after', 'the next transaction is applied once');
$node_subscriber->safe_psql('postgres',
	"ALTER DATABASE postgres RESET yb_test_subscription_skip_feedback");
restart_worker();
$node_publisher->safe_psql('postgres', "INSERT INTO tab_pull VALUES (6, 'confirmed')");
$node_publisher->wait_for_catchup($sub);
ok( $node_publisher->poll_query_until('postgres',
		"SELECT confirmed_flush_lsn > '$flush_before' FROM pg_replication_slots WHERE slot_name = '$sub'"),
	'confirmation resumes with feedback');

# An apply error is reported with the upstream context and retried until the
# conflict is removed.
$log_offset = -s $node_subscriber->logfile;
$node_subscriber->safe_psql('postgres', "INSERT INTO tab_pull VALUES (7, 'local')");
$node_publisher->safe_psql('postgres', "INSERT INTO tab_pull VALUES (7, 'remote')");
$node_subscriber->wait_for_log(
	qr/duplicate key value violates unique constraint "tab_pull_pkey".*\n(?:.*DETAIL:.*\n)?.*CONTEXT:.* during message type "INSERT" for replication target relation "public.tab_pull"/m,
	$log_offset);
pass('a conflict is reported with its upstream context');
$node_subscriber->safe_psql('postgres', "DELETE FROM tab_pull WHERE a = 7");
$node_publisher->wait_for_catchup($sub);
is($node_subscriber->safe_psql('postgres', "SELECT b FROM tab_pull WHERE a = 7"),
	'remote', 'the change applies once the conflict is gone');

# A publisher DDL replicates no row and so is not confirmed by itself; a later
# change is still applied, and its confirmation covers the DDL.
$node_publisher->safe_psql('postgres',
	"CREATE TABLE tab_unrelated (a int PRIMARY KEY)");
$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_pull VALUES (8, 'after ddl')");
$node_publisher->wait_for_catchup($sub);
is($node_subscriber->safe_psql('postgres', "SELECT b FROM tab_pull WHERE a = 8"),
	'after ddl', 'a change after a publisher DDL is applied');

# A peek returns everything committed before it started, even from a slot whose
# restart point is far behind: each new decoding session answers empty until
# it catches up.
$node_publisher->safe_psql('postgres',
	"SELECT 1 FROM pg_create_logical_replication_slot('tap_pull_peek', 'pgoutput')");
my $peeked = '';
for my $i (1 .. 5)
{
	$node_publisher->safe_psql('postgres',
		"INSERT INTO tab_pull VALUES (" . (200 + $i) . ", 'peek')");
	$peeked .= $node_publisher->safe_psql('postgres', q{
		SET yb_disable_catalog_version_check = on;
		SELECT count(*) FROM pg_logical_slot_peek_binary_changes('tap_pull_peek',
		    NULL, NULL, 'proto_version', '1', 'publication_names', 'tap_pub_pull')
		 WHERE get_byte(data, 0) = ascii('I')}) . ' ';
}
is($peeked, '1 2 3 4 5 ', 'a peek right after each commit returns it');
$node_publisher->safe_psql('postgres',
	"SELECT pg_drop_replication_slot('tap_pull_peek')");

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");
is($node_publisher->safe_psql('postgres',
		"SELECT count(*) FROM pg_replication_slots WHERE slot_name = '$sub'"),
	'0', 'dropping the subscription drops its slot');

done_testing();
