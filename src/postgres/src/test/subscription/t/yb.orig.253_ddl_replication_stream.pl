# Copyright (c) YugabyteDB, Inc.

# A replicated DDL inside a transaction the publisher streams while it is in
# progress (streaming = on).  The apply worker spools the stream and runs the
# DDL when the commit arrives, as for any other transaction; a tablesync
# worker's catch-up stops before such a transaction just the same.
#
# Only a PostgreSQL publisher streams transactions in progress.  See
# yb.orig.250_ddl_replication.pl for the queue rows it gets written by hand.
use strict;
use warnings;
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node_publisher = PostgreSQL::Test::Cluster->new('publisher');
$node_publisher->init(allows_streaming => 'logical');
$node_publisher->append_conf('postgresql.conf', 'logical_decoding_work_mem = 64kB');
$node_publisher->start;

my $node_subscriber = PostgreSQL::Test::Cluster->new('subscriber');
$node_subscriber->init(allows_streaming => 'logical');
$node_subscriber->start;

if ($node_publisher->can('is_yb') && $node_publisher->is_yb)
{
	plan skip_all => 'a YugabyteDB publisher does not stream transactions in progress';
}
if ($node_subscriber->safe_psql('postgres',
		"SELECT coalesce(current_setting('yb_subscription_replicate_ddl', true), 'missing')")
	eq 'missing')
{
	plan skip_all => 'subscriber was not built with yb_subscription_replicate_ddl';
}
$node_publisher->reload;

my $queue    = 'yb_xcluster_ddl_replication.ddl_queue';
my $sub_user = $node_subscriber->safe_psql('postgres', 'SELECT current_user');
my $query_id = 0;

sub queue_row
{
	my ($ddl) = @_;

	$query_id++;
	return qq{
		INSERT INTO $queue VALUES (
			(extract(epoch FROM clock_timestamp()) * 1000000)::bigint, $query_id,
			jsonb_build_object('version', 1, 'query', \$tap_ddl\$$ddl\$tap_ddl\$,
				'command_tag', 'DDL', 'user', '$sub_user', 'schema', 'public',
				'new_rel_map', '[]'::jsonb));
	};
}

sub sub_query
{
	return $node_subscriber->safe_psql('postgres', $_[0]);
}

sub streamed
{
	my ($slot) = @_;
	return $node_publisher->safe_psql('postgres',
		"SELECT stream_txns > 0 FROM pg_stat_replication_slots WHERE slot_name = '$slot'");
}

$node_publisher->safe_psql('postgres', qq{
	CREATE SCHEMA yb_xcluster_ddl_replication;
	CREATE TABLE $queue (ddl_end_time bigint NOT NULL, query_id bigint NOT NULL,
		yb_data jsonb NOT NULL, PRIMARY KEY (ddl_end_time, query_id));
	CREATE TABLE tab_s (a int PRIMARY KEY, b text);
	CREATE PUBLICATION tap_pub_stream FOR ALL TABLES;
});
$node_subscriber->safe_psql('postgres', q{
	CREATE EXTENSION yb_xcluster_ddl_replication;
	CREATE TABLE tab_s (a int PRIMARY KEY, b text);
});
$node_subscriber->safe_psql('postgres',
	"DO \$\$ BEGIN EXECUTE format('ALTER DATABASE %I SET yb_subscription_replicate_ddl = on', current_database()); END \$\$"
);
my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';

# The apply worker: a DDL between two halves of a streamed transaction.
my $sub = 'tap_sub_stream';
$node_subscriber->safe_psql('postgres', qq{
	CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_stream WITH (streaming = on);
});
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_subscription_rel WHERE srsubstate <> 'r'")
  or die 'the subscription did not synchronize';

my $ddl = 'ALTER TABLE tab_s ADD COLUMN c int DEFAULT 0';
$node_publisher->safe_psql('postgres', qq{
	BEGIN;
	INSERT INTO tab_s SELECT i, md5(i::text) FROM generate_series(1, 3000) i;
	$ddl;
	@{[ queue_row($ddl) ]}
	INSERT INTO tab_s SELECT i, md5(i::text), 1 FROM generate_series(3001, 6000) i;
	COMMIT;
});
ok( $node_subscriber->poll_query_until('postgres',
		"SELECT count(*) = 6000 FROM tab_s"),
	'a streamed transaction with a DDL is applied');
is(sub_query("SELECT c, count(*) FROM tab_s GROUP BY c ORDER BY c"),
	"0|3000\n1|3000", 'the rows on both sides of the DDL have their shape');
is(streamed($sub), 't', 'the publisher streamed it');

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");

# The tablesync worker: a streamed transaction with a DDL while a copy is held
# open, as in yb.orig.251_ddl_replication_tablesync.pl.  tab_t is the only table
# with something to copy.
$node_publisher->safe_psql('postgres', q{
	DROP TABLE tab_s;
	CREATE TABLE tab_t (a int PRIMARY KEY, b text);
	INSERT INTO tab_t SELECT i, 'copied' FROM generate_series(1, 3) i;
});
my $gate = PostgreSQL::Test::Utils::tempdir() . '/tab_t_gate';
$node_subscriber->safe_psql('postgres', qq{
	DROP TABLE tab_s;
	CREATE TABLE tab_t (a int PRIMARY KEY, b text);
	CREATE FUNCTION tab_t_hold() RETURNS trigger LANGUAGE plpgsql AS \$\$
	BEGIN
		IF NEW.b = 'copied' THEN
			RAISE LOG 'tab_t copies row %', NEW.a;
			FOR i IN 1..600 LOOP
				EXIT WHEN (pg_stat_file('$gate', true)).modification IS NOT NULL;
				PERFORM pg_sleep(0.5);
			END LOOP;
		END IF;
		RETURN NEW;
	END \$\$;
	CREATE TRIGGER tab_t_hold BEFORE INSERT ON tab_t
		FOR EACH ROW EXECUTE FUNCTION tab_t_hold();
	ALTER TABLE tab_t ENABLE ALWAYS TRIGGER tab_t_hold;
});

my $log_offset = -s $node_subscriber->logfile;
$sub = 'tap_sub_stream2';
$node_subscriber->safe_psql('postgres', qq{
	CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_stream WITH (streaming = on);
});
$node_subscriber->wait_for_log(qr/tab_t copies row/, $log_offset);

$ddl = 'CREATE TABLE tab_other (a int PRIMARY KEY)';
$node_publisher->safe_psql('postgres', qq{
	BEGIN;
	INSERT INTO tab_t SELECT i, 'before' FROM generate_series(100, 3099) i;
	$ddl;
	@{[ queue_row($ddl) ]}
	INSERT INTO tab_t SELECT i, 'after' FROM generate_series(3100, 6099) i;
	COMMIT;
});

$node_subscriber->wait_for_log(
	qr/waits for table synchronization before a replicated DDL/, $log_offset);
pass('a streamed DDL waits for a table that has started its copy');
append_to_file($gate, '');

$node_subscriber->wait_for_log(qr/stops before a replicated DDL/, $log_offset);
pass('the catch-up stops before the streamed transaction');

ok( $node_subscriber->poll_query_until('postgres',
		"SELECT count(*) = 6003 FROM tab_t"),
	'the streamed transaction is applied after the copy');
is(sub_query("SELECT b, count(*) FROM tab_t GROUP BY b ORDER BY b"),
	"after|3000\nbefore|3000\ncopied|3",
	'every row of it lands once');
is(sub_query("SELECT to_regclass('tab_other') IS NOT NULL"), 't', 'the DDL ran');
is(streamed($sub), 't', 'the publisher streamed it');

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");
$node_subscriber->safe_psql('postgres',
	"DO \$\$ BEGIN EXECUTE format('ALTER DATABASE %I RESET yb_subscription_replicate_ddl', current_database()); END \$\$"
);

done_testing();
