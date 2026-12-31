# Copyright (c) YugabyteDB, Inc.

# DDL run on the publisher is replayed by the apply worker, at the DDL's
# position among the row changes and in the same transaction as them.
#
# The publisher queues each DDL as a row of yb_xcluster_ddl_replication.ddl_queue
# and publishes that table; the subscriber runs the statement when the row
# arrives (yb_subscription_replicate_ddl).  A YugabyteDB publisher queues the
# rows itself, through the yb_xcluster_ddl_replication extension in its source
# role.  A PostgreSQL publisher has no such extension, so this test writes the
# row by hand in the DDL's transaction: the subscriber cannot tell the
# difference, which is what lets one test cover both.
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

if ($node_subscriber->safe_psql('postgres',
		"SELECT coalesce(current_setting('yb_subscription_replicate_ddl', true), 'missing')")
	eq 'missing')
{
	plan skip_all => 'subscriber was not built with yb_subscription_replicate_ddl';
}

my $pub_is_yb = $node_publisher->can('is_yb') && $node_publisher->is_yb;
my $sub       = 'tap_sub_ddl';
my $queue     = 'yb_xcluster_ddl_replication.ddl_queue';
my $done      = 'yb_xcluster_ddl_replication.replicated_ddls';
my $sub_user  = $node_subscriber->safe_psql('postgres', 'SELECT current_user');
my $query_id  = 0;

# The statement that queues $ddl on a PostgreSQL publisher, to run in the same
# transaction as $ddl.  Empty for a YugabyteDB publisher, which queues it itself.
# %opt: user (role the subscriber runs it as), tables and indexes (names the
# DDL creates, as the extension reports them in new_rel_map).
sub queue_row
{
	my ($ddl, %opt) = @_;
	return '' if $pub_is_yb;

	my $user = $opt{user} // $sub_user;
	my @rels;
	push @rels, qq[{"rel_name": "$_", "rel_namespace": "public", "relfile_oid": 1}]
	  for @{ $opt{tables} // [] };
	push @rels,
	  qq[{"rel_name": "$_", "rel_namespace": "public", "relfile_oid": 1, "is_index": true}]
	  for @{ $opt{indexes} // [] };
	my $rels = '[' . join(', ', @rels) . ']';
	$query_id++;
	return qq{
		INSERT INTO $queue VALUES (
			(extract(epoch FROM clock_timestamp()) * 1000000)::bigint, $query_id,
			jsonb_build_object('version', 1, 'query', \$tap_ddl\$$ddl\$tap_ddl\$,
				'command_tag', 'DDL', 'user', '$user', 'schema', 'public',
				'new_rel_map', '$rels'::jsonb));
	};
}

# Runs one DDL on the publisher, as its own transaction.
sub pub_ddl
{
	my ($ddl, %opt) = @_;
	my $row = queue_row($ddl, %opt);
	$node_publisher->safe_psql('postgres', $row eq '' ? $ddl : "BEGIN; $ddl; $row COMMIT;");
	return;
}

sub restart_worker
{
	$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION $sub DISABLE");
	$node_subscriber->poll_query_until('postgres',
		"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = '$sub' AND pid IS NOT NULL")
	  or die "the apply worker did not exit";
	$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION $sub ENABLE");
	return;
}

sub set_sub_guc
{
	my ($name, $value) = @_;
	my $action = defined $value ? "SET $name = $value" : "RESET $name";
	$node_subscriber->safe_psql('postgres',
		"DO \$\$ BEGIN EXECUTE format('ALTER DATABASE %I $action', current_database()); END \$\$");
	return;
}

sub sub_query
{
	return $node_subscriber->safe_psql('postgres', $_[0]);
}

# Both sides need the queue.  The subscriber also needs replicated_ddls, which
# is where it records what it ran.
if ($pub_is_yb)
{
	$node_publisher->safe_psql('postgres', q{
		CREATE EXTENSION yb_xcluster_ddl_replication;
		DO $$ BEGIN EXECUTE format(
			'ALTER DATABASE %I SET yb_xcluster_ddl_replication.TEST_replication_role_override = ''SOURCE''',
			current_database()); END $$;
	});
}
else
{
	$node_publisher->safe_psql('postgres', qq{
		CREATE SCHEMA yb_xcluster_ddl_replication;
		CREATE TABLE $queue (ddl_end_time bigint NOT NULL, query_id bigint NOT NULL,
			yb_data jsonb NOT NULL, PRIMARY KEY (ddl_end_time, query_id));
	});
}
$node_subscriber->safe_psql('postgres', 'CREATE EXTENSION yb_xcluster_ddl_replication');

# tab_extra has a column and an index only the subscriber has.
$node_publisher->safe_psql('postgres', q{
	CREATE TABLE tab_ddl (a int PRIMARY KEY, b text);
	CREATE TABLE tab_extra (a int PRIMARY KEY, b text);
	CREATE PUBLICATION tap_pub_ddl FOR ALL TABLES;
});
$node_subscriber->safe_psql('postgres', q{
	CREATE TABLE tab_ddl (a int PRIMARY KEY, b text);
	CREATE TABLE tab_extra (a int PRIMARY KEY, b text, local_note text DEFAULT 'local');
	CREATE INDEX tab_extra_local_idx ON tab_extra (local_note);
});

if ($pub_is_yb
	&& $node_publisher->safe_psql('postgres',
		"SELECT count(*) FROM pg_publication_tables WHERE schemaname = 'yb_xcluster_ddl_replication'")
	eq '0')
{
	plan skip_all => 'the YugabyteDB publisher does not publish its DDL queue';
}

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';

# With the setting off the queue is an ordinary table: its rows are applied and
# nothing is run.
$node_subscriber->safe_psql('postgres', qq{
	CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_ddl WITH (copy_data = false);
});
pub_ddl('CREATE TABLE tab_off (a int PRIMARY KEY)', tables => ['tab_off']);

# A YugabyteDB walsender adds a new table to its stream when it reaches the
# CREATE, and fails for good if the table is gone by then.  Let it get there.
$node_publisher->wait_for_catchup($sub);
pub_ddl('DROP TABLE tab_off');
$node_publisher->wait_for_catchup($sub);
is(sub_query("SELECT count(*) FROM $queue"),
	'2', 'with the setting off, queue rows are applied as data');
is(sub_query("SELECT to_regclass('tab_off') IS NULL"),
	't', 'with the setting off, no DDL is run');
is(sub_query("SELECT count(*) FROM $done"),
	'0', 'with the setting off, nothing is recorded as run');

# The workers read database settings when they start.
set_sub_guc('yb_subscription_replicate_ddl', 'on');
restart_worker();

# A column added between two inserts, each in its own transaction.
$node_publisher->safe_psql('postgres', "INSERT INTO tab_ddl VALUES (1, 'one')");
pub_ddl('ALTER TABLE tab_ddl ADD COLUMN c int DEFAULT 7');
$node_publisher->safe_psql('postgres', "INSERT INTO tab_ddl VALUES (2, 'two', 22)");
$node_publisher->wait_for_catchup($sub);
is( sub_query("SELECT string_agg(a || '/' || b || '/' || c, ',' ORDER BY a) FROM tab_ddl"),
	'1/one/7,2/two/22',
	'a column added on the publisher is added before the rows that use it');
is(sub_query("SELECT count(*) FROM $done"), '1', 'the DDL is recorded as run');

# The same in one transaction: rows of both shapes around the DDL.
my $ddl = 'ALTER TABLE tab_ddl ADD COLUMN d text';
$node_publisher->safe_psql('postgres', qq{
	BEGIN;
	INSERT INTO tab_ddl VALUES (3, 'three', 33);
	$ddl;
	@{[ queue_row($ddl) ]}
	INSERT INTO tab_ddl VALUES (4, 'four', 44, 'd4');
	COMMIT;
});
$node_publisher->wait_for_catchup($sub);
is( sub_query(
		"SELECT string_agg(a || '/' || c || '/' || coalesce(d, '-'), ',' ORDER BY a) FROM tab_ddl WHERE a > 2"),
	'3/33/-,4/44/d4',
	'DDL in the middle of a transaction is run between the rows around it');

pub_ddl('ALTER TABLE tab_ddl DROP COLUMN b');
$node_publisher->safe_psql('postgres', "INSERT INTO tab_ddl VALUES (5, 55, 'd5')");
$node_publisher->wait_for_catchup($sub);
is( sub_query(
		"SELECT count(*) FROM information_schema.columns WHERE table_name = 'tab_ddl' AND column_name = 'b'"),
	'0', 'a dropped column is dropped');
is(sub_query("SELECT c || '/' || d FROM tab_ddl WHERE a = 5"),
	'55/d5', 'rows without the dropped column apply');

# An index with a derived name gets the publisher's name, so that the DROP by
# name finds it.
pub_ddl('CREATE INDEX ON tab_ddl (c)', indexes => ['tab_ddl_c_idx']);
$node_publisher->wait_for_catchup($sub);
is(sub_query("SELECT indisvalid FROM pg_index WHERE indexrelid = 'tab_ddl_c_idx'::regclass"),
	't', 'an index created on the publisher is built');
pub_ddl('DROP INDEX tab_ddl_c_idx');
$node_publisher->wait_for_catchup($sub);
is(sub_query("SELECT to_regclass('tab_ddl_c_idx') IS NULL"), 't', 'and dropped');

# Objects a table depends on, then the table, with rows in its creating
# transaction.  The table is subscribed at that point with nothing to copy.
pub_ddl('CREATE SCHEMA ddl_sch');
pub_ddl(q{CREATE TYPE ddl_sch.mood AS ENUM ('sad', 'ok', 'happy')});
pub_ddl(
	q{CREATE FUNCTION ddl_sch.twice(int) RETURNS int LANGUAGE sql IMMUTABLE AS 'SELECT $1 * 2'}
);
$ddl =
  'CREATE TABLE tab_new (a int PRIMARY KEY, m ddl_sch.mood, t int CHECK (t = ddl_sch.twice(a)))';
$node_publisher->safe_psql('postgres', qq{
	BEGIN;
	$ddl;
	@{[ queue_row($ddl, tables => ['tab_new']) ]}
	INSERT INTO tab_new VALUES (1, 'ok', 2);
	COMMIT;
});
$node_publisher->safe_psql('postgres', "INSERT INTO tab_new VALUES (2, 'happy', 4)");
$node_publisher->wait_for_catchup($sub);
is(sub_query("SELECT string_agg(a || '/' || m || '/' || t, ',' ORDER BY a) FROM tab_new"),
	'1/ok/2,2/happy/4',
	'a table created on the publisher is created and receives its rows');
is( sub_query(
		"SELECT srsubstate FROM pg_subscription_rel WHERE srrelid = 'tab_new'::regclass"),
	'r', 'the new table is subscribed as ready');

pub_ddl('DROP TABLE tab_new');
$node_publisher->wait_for_catchup($sub);
is(sub_query("SELECT to_regclass('tab_new') IS NULL"), 't', 'a dropped table is dropped');
is( sub_query(
		"SELECT count(*) FROM pg_subscription_rel r WHERE NOT EXISTS (SELECT 1 FROM pg_class c WHERE c.oid = r.srrelid)"),
	'0', 'and no longer subscribed');

# A PostgreSQL publisher replicates TRUNCATE as its own message, so only a
# YugabyteDB publisher has it in the queue.
if ($pub_is_yb)
{
	$node_publisher->safe_psql('postgres', "INSERT INTO tab_extra VALUES (1, 'gone')");
	$node_publisher->safe_psql('postgres', 'TRUNCATE tab_extra');
	$node_publisher->safe_psql('postgres', "INSERT INTO tab_extra VALUES (2, 'kept')");
	$node_publisher->wait_for_catchup($sub);
	is(sub_query("SELECT string_agg(a::text, ',') FROM tab_extra"),
		'2', 'TRUNCATE is replayed between the rows around it');
}

# Columns and indexes only the subscriber has survive a replayed DDL.
pub_ddl('ALTER TABLE tab_extra ADD COLUMN c int');
$node_publisher->safe_psql('postgres', "INSERT INTO tab_extra VALUES (3, 'three', 30)");
$node_publisher->wait_for_catchup($sub);
is(sub_query("SELECT b || '/' || c || '/' || local_note FROM tab_extra WHERE a = 3"),
	'three/30/local', 'a column only the subscriber has is kept and filled');
is(sub_query("SELECT indisvalid FROM pg_index WHERE indexrelid = 'tab_extra_local_idx'::regclass"),
	't', 'an index only the subscriber has is kept');

# A DDL the subscriber cannot run stops it there.  The operator runs it by hand
# (here it is already in place) and records its key; the rest of the
# transaction, and everything after, then applies.
$node_subscriber->safe_psql('postgres', 'ALTER TABLE tab_ddl ADD COLUMN e int');
my $log_offset = -s $node_subscriber->logfile;
$ddl = 'ALTER TABLE tab_ddl ADD COLUMN e int';
$node_publisher->safe_psql('postgres', qq{
	BEGIN;
	$ddl;
	@{[ queue_row($ddl) ]}
	INSERT INTO tab_ddl VALUES (6, 66, 'd6', 600);
	COMMIT;
});
$node_subscriber->wait_for_log(
	qr/replaying replicated DDL \(ddl_end_time \d+, query_id \d+\): ALTER TABLE tab_ddl ADD COLUMN e int/,
	$log_offset);
is(sub_query("SELECT count(*) FROM tab_ddl WHERE a = 6"),
	'0', 'a failing DDL holds back the rows of its transaction');
my $key = $node_publisher->safe_psql('postgres',
	"SELECT ddl_end_time || ', ' || query_id FROM $queue ORDER BY ddl_end_time DESC LIMIT 1");
$node_subscriber->safe_psql('postgres',
	qq{INSERT INTO $done VALUES ($key, '{"query": "run by hand"}')});
ok( $node_subscriber->poll_query_until('postgres', "SELECT e = 600 FROM tab_ddl WHERE a = 6"),
	'recording the DDL as run by hand lets its transaction apply');

# A DDL run as a role the subscriber does not have stops it, rather than
# leaving the object owned by the subscription owner.
$node_publisher->safe_psql('postgres', 'CREATE ROLE regress_ddl_owner SUPERUSER');
$log_offset = -s $node_subscriber->logfile;
$ddl        = 'CREATE TABLE tab_owned (a int PRIMARY KEY)';
my $row = queue_row($ddl, tables => ['tab_owned'], user => 'regress_ddl_owner');
$node_publisher->safe_psql('postgres',
	"BEGIN; SET LOCAL ROLE regress_ddl_owner; $ddl; RESET ROLE; $row COMMIT;");
$node_subscriber->wait_for_log(qr/role "regress_ddl_owner" does not exist/, $log_offset);
is(sub_query("SELECT to_regclass('tab_owned') IS NULL"),
	't', 'a DDL whose role is missing is not run');
$node_subscriber->safe_psql('postgres', 'CREATE ROLE regress_ddl_owner SUPERUSER');
ok( $node_subscriber->poll_query_until('postgres',
		"SELECT pg_get_userbyid(relowner) = 'regress_ddl_owner' FROM pg_class WHERE relname = 'tab_owned'"),
	'once the role exists the DDL runs, and the role owns the table');

# A statement that is not a supported DDL is refused, whatever the row claims.
# Only a hand-written row can carry one.
if (!$pub_is_yb)
{
	$log_offset = -s $node_subscriber->logfile;
	$node_publisher->safe_psql('postgres',
		queue_row(q{INSERT INTO tab_extra VALUES (99, 'injected')}));
	$node_subscriber->wait_for_log(qr/cannot replay replicated statement of type INSERT/,
		$log_offset);
	$key = $node_publisher->safe_psql('postgres',
		"SELECT ddl_end_time || ', ' || query_id FROM $queue ORDER BY ddl_end_time DESC LIMIT 1");
	$node_subscriber->safe_psql('postgres',
		qq{INSERT INTO $done VALUES ($key, '{"query": "refused"}')});
	$node_publisher->wait_for_catchup($sub);
	is(sub_query("SELECT count(*) FROM tab_extra WHERE a = 99"),
		'0', 'a queue row carrying a statement that is not DDL is not run');
}

# The DDL is part of the apply transaction.  When a later row of that
# transaction fails, the DDL is rolled back with it, and runs again on the
# retry; were it committed on its own, the retry would fail on the column.
$node_subscriber->safe_psql('postgres', "INSERT INTO tab_ddl (a) VALUES (7)");
$log_offset = -s $node_subscriber->logfile;
$ddl        = 'ALTER TABLE tab_ddl ADD COLUMN f int';
$node_publisher->safe_psql('postgres', qq{
	BEGIN;
	$ddl;
	@{[ queue_row($ddl) ]}
	INSERT INTO tab_ddl (a, f) VALUES (7, 700);
	COMMIT;
});
$node_subscriber->wait_for_log(qr/duplicate key value violates unique constraint/, $log_offset);
is( sub_query(
		"SELECT count(*) FROM information_schema.columns WHERE table_name = 'tab_ddl' AND column_name = 'f'"),
	'0', 'a DDL is rolled back when a later row of its transaction fails');
$node_subscriber->safe_psql('postgres', "DELETE FROM tab_ddl WHERE a = 7");
ok($node_subscriber->poll_query_until('postgres', "SELECT f = 700 FROM tab_ddl WHERE a = 7"),
	'and runs again when the transaction is retried');

# The progress row commits with the DDL, so a restarted worker resumes after
# that transaction instead of running the DDL a second time.
restart_worker();
$node_publisher->safe_psql('postgres', "INSERT INTO tab_ddl (a, f) VALUES (8, 800)");
ok($node_subscriber->poll_query_until('postgres', "SELECT count(*) = 1 FROM tab_ddl WHERE a = 8"),
	'a restarted worker does not run the DDL again');

ok( sub_query("SELECT apply_error_count FROM pg_stat_subscription_stats WHERE subname = '$sub'") > 0,
	'the failures above were reported as apply errors');

# A publication of a schema sends the rows of a table created there from its
# creation on.  A YugabyteDB publisher does not support them.
if (!$pub_is_yb)
{
	$node_publisher->safe_psql('postgres',
		"CREATE PUBLICATION tap_pub_ddl_schema FOR TABLES IN SCHEMA public, TABLE $queue");
	$node_publisher->wait_for_catchup($sub);
	$node_subscriber->safe_psql('postgres',
		"ALTER SUBSCRIPTION $sub SET PUBLICATION tap_pub_ddl_schema WITH (copy_data = false)");
	$ddl = 'CREATE TABLE tab_in_schema (a int PRIMARY KEY)';
	$node_publisher->safe_psql('postgres', qq{
		BEGIN;
		$ddl;
		@{[ queue_row($ddl, tables => ['tab_in_schema']) ]}
		INSERT INTO tab_in_schema VALUES (1);
		COMMIT;
	});
	ok( $node_subscriber->poll_query_until('postgres',
			"SELECT to_regclass('tab_in_schema') IS NOT NULL"),
		'a table created in a published schema is created');
	$node_publisher->wait_for_catchup($sub);
	is(sub_query('SELECT count(*) FROM tab_in_schema'),
		'1', 'and receives the rows of its creating transaction');
}

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");
set_sub_guc('yb_subscription_replicate_ddl', undef);

done_testing();
