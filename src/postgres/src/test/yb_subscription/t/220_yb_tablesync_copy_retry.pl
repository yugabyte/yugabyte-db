# Copyright (c) YugabyteDB, Inc.

# An initial table copy that fails part way is retried on a clean table.
#
# The copy commits every yb_default_copy_from_rows_per_transaction rows, so a
# failure after the first batch leaves rows behind.  The retry has to remove
# them: otherwise it fails on a duplicate key for ever, or, on a table without
# a primary key, copies every row a second time.
#
# The failure is a CHECK constraint that only the subscriber has, violated by
# one row near the end of the table.  The publisher's rows come back in key
# order, so the batches before that row are committed by then.  Fixing the row
# on the publisher lets a later attempt through.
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

my $rows = 5000;
my $bad_row = 4500;

# A YugabyteDB table scans in key order only with a range key.  PostgreSQL
# returns heap order, which is insertion order here.
my $pub_key =
  ($node_publisher->can('is_yb') && $node_publisher->is_yb)
  ? 'PRIMARY KEY (a ASC)'
  : 'PRIMARY KEY (a)';

$node_publisher->safe_psql('postgres', qq{
	CREATE TABLE tab_copy_pk (a int, b text, $pub_key);
	CREATE TABLE tab_copy_nopk (a int, b text, $pub_key);
	CREATE TABLE tab_copy_idx (a int, b text, c int, $pub_key);
	INSERT INTO tab_copy_pk
	  SELECT g, CASE WHEN g = $bad_row THEN 'bad' ELSE 'ok' END
	  FROM generate_series(1, $rows) g;
	INSERT INTO tab_copy_nopk SELECT * FROM tab_copy_pk;
	INSERT INTO tab_copy_idx SELECT a, b, a FROM tab_copy_pk;
	CREATE TABLE tab_copy_child (id int PRIMARY KEY, a int REFERENCES tab_copy_pk (a));
	INSERT INTO tab_copy_child SELECT g, g FROM generate_series(1, 10) g;
	CREATE PUBLICATION tap_pub_copy
	  FOR TABLE tab_copy_pk, tab_copy_nopk, tab_copy_idx;
	CREATE PUBLICATION tap_pub_copy_child FOR TABLE tab_copy_child;
});

$node_subscriber->safe_psql('postgres', q{
	CREATE TABLE tab_copy_pk (a int PRIMARY KEY, b text CHECK (b <> 'bad'));
	CREATE TABLE tab_copy_nopk (a int, b text CHECK (b <> 'bad'));
	CREATE TABLE tab_copy_idx (a int PRIMARY KEY, b text CHECK (b <> 'bad'), c int);
	CREATE UNIQUE INDEX tab_copy_idx_c ON tab_copy_idx (c);
	CREATE TABLE tab_copy_child (id int PRIMARY KEY, a int REFERENCES tab_copy_pk (a));
});

# Several batches before the bad row.  The worker reads database settings when
# it starts.
$node_subscriber->safe_psql('postgres',
	"ALTER DATABASE postgres SET yb_default_copy_from_rows_per_transaction = 1000");

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';

# tab_copy_child has no bad row and syncs.  Foreign keys are not enforced for a
# replica-role load, so it holds rows that reference tab_copy_pk while that
# table's failed copies are being removed, which a plain TRUNCATE would refuse.
# It has a subscription of its own: behind tables that keep failing it could
# wait for a tablesync worker for ever.
$node_subscriber->safe_psql('postgres', qq{
	CREATE SUBSCRIPTION tap_sub_copy_child CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_copy_child;
});
$node_subscriber->poll_query_until('postgres',
	"SELECT srsubstate IN ('r', 's') FROM pg_subscription_rel WHERE srrelid = 'tab_copy_child'::regclass")
  or die "tab_copy_child did not sync";

$node_subscriber->safe_psql('postgres', qq{
	CREATE SUBSCRIPTION tap_sub_copy CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_copy;
});

# Every table has to fail more than once, or the retry is not what is tested.
$node_subscriber->poll_query_until('postgres',
	"SELECT sync_table_error_count >= 9 FROM pg_stat_subscription_stats WHERE subname = 'tap_sub_copy'")
  or die "the copies did not fail";
is($node_subscriber->safe_psql('postgres',
		"SELECT count(*) FROM pg_subscription_rel WHERE srsubstate IN ('r', 's')"),
	'1', 'no table with the bad row syncs');

$node_publisher->safe_psql('postgres', qq{
	UPDATE tab_copy_pk SET b = 'ok' WHERE a = $bad_row;
	UPDATE tab_copy_nopk SET b = 'ok' WHERE a = $bad_row;
	UPDATE tab_copy_idx SET b = 'ok' WHERE a = $bad_row;
});

ok( $node_subscriber->poll_query_until('postgres',
		"SELECT count(*) = 0 FROM pg_subscription_rel WHERE srsubstate NOT IN ('r', 's')"),
	'every table syncs once the row is fixed');

is($node_subscriber->safe_psql('postgres',
		"SELECT count(*), count(DISTINCT a) FROM tab_copy_pk"),
	"$rows|$rows", 'table with a primary key holds each row once');
is($node_subscriber->safe_psql('postgres',
		"SELECT count(*), count(DISTINCT a) FROM tab_copy_nopk"),
	"$rows|$rows", 'table without a primary key holds each row once');

is($node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_copy_child"),
	'10', 'rows referencing a table whose copy was removed are kept');

# The table and its index must agree after the truncate and the second copy.
is($node_subscriber->safe_psql('postgres',
		"/*+ SeqScan(tab_copy_idx) */ SELECT count(*) FROM tab_copy_idx WHERE c > 0"),
	"$rows", 'indexed table holds each row once');
is($node_subscriber->safe_psql('postgres',
		"/*+ IndexOnlyScan(tab_copy_idx tab_copy_idx_c) */ SELECT count(*) FROM tab_copy_idx WHERE c > 0"),
	"$rows", 'its secondary index holds each row once');

# Changes made after the copy still arrive.
$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_copy_pk VALUES ($rows + 1, 'ok')");
ok( $node_subscriber->poll_query_until('postgres',
		"SELECT count(*) = $rows + 1 FROM tab_copy_pk"),
	'a change after the copy is applied');

$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION tap_sub_copy DISABLE");
$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub_copy");
$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION tap_sub_copy_child DISABLE");
$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub_copy_child");

# A table that is itself published is not emptied: its new DocDB table would
# not be the one the publication's slots stream.  The retry fails until the
# user truncates it.
$node_publisher->safe_psql('postgres', qq{
	CREATE TABLE tab_copy_pub (a int, b text, $pub_key);
	INSERT INTO tab_copy_pub
	  SELECT g, CASE WHEN g = 2500 THEN 'bad' ELSE 'ok' END
	  FROM generate_series(1, 3000) g;
	CREATE PUBLICATION tap_pub_pub FOR TABLE tab_copy_pub;
});
$node_subscriber->safe_psql('postgres',
	"CREATE TABLE tab_copy_pub (a int PRIMARY KEY, b text CHECK (b <> 'bad'))");
$node_subscriber->safe_psql('postgres',
	"CREATE PUBLICATION tap_pub_cascade FOR TABLE tab_copy_pub");
$node_subscriber->safe_psql('postgres', qq{
	CREATE SUBSCRIPTION tap_sub_pub CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_pub;
});
$node_subscriber->poll_query_until('postgres',
	"SELECT sync_table_error_count >= 1 FROM pg_stat_subscription_stats WHERE subname = 'tap_sub_pub'")
  or die "the copy did not fail";
$node_publisher->safe_psql('postgres',
	"UPDATE tab_copy_pub SET b = 'ok' WHERE a = 2500");

# Without the rule the next attempt would sync the table.
$node_subscriber->poll_query_until('postgres',
	"SELECT sync_table_error_count >= 4 FROM pg_stat_subscription_stats WHERE subname = 'tap_sub_pub'")
  or die "the copy was not retried";
is($node_subscriber->safe_psql('postgres',
		"SELECT srsubstate FROM pg_subscription_rel WHERE srrelid = 'tab_copy_pub'::regclass"),
	'd', 'a published table is not synced over its failed copy');
is($node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_copy_pub"),
	'2000', 'and the failed copy is left for the user');

$node_subscriber->safe_psql('postgres', "TRUNCATE tab_copy_pub");
ok( $node_subscriber->poll_query_until('postgres',
		"SELECT srsubstate IN ('r', 's') FROM pg_subscription_rel WHERE srrelid = 'tab_copy_pub'::regclass"),
	'it syncs once the user has truncated it');
is($node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_copy_pub"),
	'3000', 'with every row');

$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION tap_sub_pub DISABLE");
$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub_pub");
$node_subscriber->safe_psql('postgres', "DROP PUBLICATION tap_pub_cascade");

# A subscription dropped between a failed copy and its retry leaves the rows of
# that copy, and says so.  Nothing but the retry would have removed them.
$node_publisher->safe_psql('postgres', qq{
	CREATE TABLE tab_copy_left (a int, b text, $pub_key);
	INSERT INTO tab_copy_left
	  SELECT g, CASE WHEN g = 2500 THEN 'bad' ELSE 'ok' END
	  FROM generate_series(1, 3000) g;
	CREATE PUBLICATION tap_pub_left FOR TABLE tab_copy_left;
});
$node_subscriber->safe_psql('postgres',
	"CREATE TABLE tab_copy_left (a int PRIMARY KEY, b text CHECK (b <> 'bad'))");
$node_subscriber->safe_psql('postgres', qq{
	CREATE SUBSCRIPTION tap_sub_left CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_left;
});

# Two batches are committed before the bad row.  Catch the table between two
# attempts, when the failed one has exited and the next has not started.
$node_subscriber->poll_query_until('postgres', q{
	SELECT (SELECT count(*) FROM tab_copy_left) = 2000
	   AND NOT EXISTS (SELECT 1 FROM pg_stat_subscription
	                   WHERE subname = 'tap_sub_left' AND relid IS NOT NULL)})
  or die "the copy did not fail part way";
$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION tap_sub_left DISABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = 'tap_sub_left' AND pid IS NOT NULL")
  or die "the workers did not exit";

my $left = $node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_copy_left");
cmp_ok($left, '>', 0, 'the failed copy left rows behind');

my ($ret, $stdout, $stderr) =
  $node_subscriber->psql('postgres', "DROP SUBSCRIPTION tap_sub_left");
like($stderr,
	qr/table "public.tab_copy_left" keeps the rows of an unfinished initial copy/,
	'DROP SUBSCRIPTION warns of the partial copy');
is($node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_copy_left"),
	$left, 'and leaves it in place');

($ret, $stdout, $stderr) = $node_subscriber->psql('postgres', qq{
	CREATE SUBSCRIPTION tap_sub_left CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_left;
});
like($stderr, qr/because it is not empty/,
	'a new subscription refuses the table until it is truncated');
$node_subscriber->safe_psql('postgres',
	"ALTER DATABASE postgres RESET yb_default_copy_from_rows_per_transaction");

done_testing();
