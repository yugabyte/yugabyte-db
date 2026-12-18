# Copyright (c) YugabyteDB, Inc.

# A long table synchronization leaves connections to a YugabyteDB publisher
# quiet for as long as it lasts:
#
#   1. A tablesync worker's slot is not polled while its COPY runs.
#   2. Nor while the tablesync worker waits in SYNCWAIT for the apply worker.
#   3. The apply worker neither reads its stream nor sends feedback while it
#      waits for a table's catch-up to reach SYNCDONE.
#
# 1 and 2 are bounded by the CDC retention of an unpolled stream
# (cdc_intent_retention_ms), 3 by the publisher's wal_sender_timeout.  Each
# window here is made longer than its bound, with a subscriber trigger that
# sleeps for the row's s seconds, and the table must still synchronize with
# every row once and no connection dropped.
use strict;
use warnings;
use File::Basename;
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
	plan skip_all => 'the windows are those of a YugabyteDB publisher';
}

sub sub_query
{
	return $node_subscriber->safe_psql('postgres', $_[0]);
}

sub pub_query
{
	return $node_publisher->safe_psql('postgres', $_[0]);
}

# The retention is a tserver flag, set on the publisher's tserver at runtime.
my $retention_ms = 10000;
my $ts_cli = dirname(dirname(dirname($ENV{YB_YSQLSH_PATH} // ''))) . '/bin/yb-ts-cli';
my ($pub_host) = $node_publisher->connstr =~ /host=(\S+)/;
# A cluster that does not use the default RPC port (the Java wrapper's
# MiniCluster picks a free one) names the publisher's tserver instead.
my $ts_addr = $ENV{YB_PUBLISHER_TSERVER_RPC_ADDR} // "$pub_host:9100";

sub set_retention
{
	my ($ms) = @_;
	return -x $ts_cli
	  && system($ts_cli, "--server_address=$ts_addr", 'set_flag',
		'cdc_intent_retention_ms', $ms) == 0;
}

# The flag outlives the test, and the harness does not reset it, so restore the
# default even when the test dies.  local $?: system() would overwrite the
# test's exit status.
my $retention_lowered = 0;
END
{
	local $?;
	set_retention(28800000) if $retention_lowered;
}

sub set_sender_timeout
{
	my ($value) = @_;
	$node_publisher->append_conf('postgresql.conf', "wal_sender_timeout = $value");
	$node_publisher->reload;
	return pub_query('SHOW wal_sender_timeout');
}

my $old_sender_timeout = pub_query('SHOW wal_sender_timeout');
my $old_status_interval = sub_query('SHOW wal_receiver_status_interval');

# The subscriber's tables have no key, so a row applied twice shows.
sub_query(q{
	CREATE OR REPLACE FUNCTION tab_sleep() RETURNS trigger LANGUAGE plpgsql AS $$
	BEGIN
		PERFORM pg_sleep(NEW.s);
		RETURN NEW;
	END $$;
});
for my $t (qw(tab_copy tab_busy tab_wait tab_catch))
{
	pub_query("DROP TABLE IF EXISTS $t");
	pub_query("CREATE TABLE $t (a int PRIMARY KEY, s float8)") if $t ne 'tab_wait';
	sub_query(qq{
		DROP TABLE IF EXISTS $t;
		CREATE TABLE $t (a int, s float8);
		CREATE TRIGGER ${t}_sleep BEFORE INSERT ON $t
		  FOR EACH ROW EXECUTE FUNCTION tab_sleep();
		ALTER TABLE $t ENABLE ALWAYS TRIGGER ${t}_sleep;
	});
}

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';

# Subscribes to a new publication of @tabs, and returns the log offsets
# before it.
sub subscribe
{
	my ($name, @tabs) = @_;
	my @offsets = (-s $node_publisher->logfile, -s $node_subscriber->logfile);
	pub_query("CREATE PUBLICATION pub_$name FOR TABLE " . join(', ', @tabs));
	sub_query(
		"CREATE SUBSCRIPTION sub_$name CONNECTION '$publisher_connstr' PUBLICATION pub_$name");
	return @offsets;
}

# A table that has not synchronized within $secs never will: a sync whose
# slot has expired restarts from the same slot and fails again.
sub wait_ready
{
	my ($t, $secs) = @_;
	for (1 .. $secs)
	{
		return 1
		  if sub_query(qq{SELECT count(*) FROM pg_subscription_rel
			WHERE srrelid = '$t'::regclass AND srsubstate = 'r'}) eq '1';
		sleep 1;
	}
	return 0;
}

sub same_rows
{
	my ($t) = @_;
	return is(
		sub_query(
			"SELECT count(*) || ':' || string_agg(a::text, ',' ORDER BY a) FROM $t"),
		pub_query(
			"SELECT count(*) || ':' || string_agg(a::text, ',' ORDER BY a) FROM $t"),
		"$t has every row once");
}

# Waits until $t's COPY runs, so that its slot's snapshot is taken, and
# returns the log offsets then.
sub copy_started
{
	my ($t) = @_;
	$node_subscriber->poll_query_until('postgres',
		"SELECT count(*) > 0 FROM pg_stat_progress_copy WHERE relid = '$t'::regclass")
	  or die "the COPY of $t did not start";
	return (-s $node_publisher->logfile, -s $node_subscriber->logfile);
}

# What went wrong on either side since the offsets.
sub dropped
{
	my ($name, $pub_offset, $sub_offset) = @_;
	my $pub_log = $node_publisher->log_content($pub_offset);
	my $sub_log = $node_subscriber->log_content($sub_offset);
	my @lines = (
		$pub_log =~ /^.*(?:due to replication timeout|is expired|unqualified for stream).*$/mg,
		$sub_log =~ /^.*(?:is expired|unqualified for stream|could not (?:receive data from|start) WAL stream|terminating logical replication worker due to timeout).*$/mg);
	my $starts = () = $sub_log =~
	  /logical replication (?:apply|table synchronization) worker for subscription "sub_$name".* has started/g;
	return (join("\n", @lines), $starts);
}

sub unsubscribe
{
	my ($name) = @_;
	sub_query("ALTER SUBSCRIPTION sub_$name DISABLE");
	sub_query("DROP SUBSCRIPTION sub_$name");
	pub_query("DROP PUBLICATION pub_$name");
	return;
}

# Windows 1 and 2: the retention is low and wal_sender_timeout high, so that
# only an unpolled slot can fail.
SKIP:
{
	skip "cannot set cdc_intent_retention_ms with $ts_cli on $ts_addr", 9
	  unless set_retention($retention_ms);
	$retention_lowered = 1;
	my $sender_timeout = set_sender_timeout('60s');
	note("windows 1 and 2: cdc_intent_retention_ms = $retention_ms, wal_sender_timeout = $sender_timeout");

	# 1. A COPY of four rows of 4s each.
	pub_query('INSERT INTO tab_copy SELECT g, 4 FROM generate_series(1, 4) g');
	my @offsets = subscribe('copy', 'tab_copy');
	my $ready = wait_ready('tab_copy', 60);
	same_rows('tab_copy');
	my ($lines, $starts) = dropped('copy', @offsets);
	note('window 1 dropped: ' . (split /\n/, $lines)[0]) if $lines ne '';
	note("window 1: $starts worker starts");
	TODO:
	{
		# The sync streams from its slot for the first time at catch-up, and
		# VirtualWAL initialization fails: "Cannot add tablet:
		# 00000000000000000000000000000000 to the polling list as it has been
		# unqualified for stream".  The restarted sync resumes from the same
		# slot and fails again.
		local $TODO = 'a tablesync slot expires during a COPY longer than its retention';
		ok($ready, 'window 1: the table synchronizes');
		is($lines, '', 'window 1: no slot expired and no connection dropped');
		is($starts, 2, 'window 1: no worker restarted');
	}
	unsubscribe('copy');

	# 2. A COPY of one row of 4s, well within the retention, which ends while
	# the apply worker applies a row of 20s: the tablesync worker waits in
	# SYNCWAIT until it is done.  The table is added once the apply worker
	# runs, so that the row can be applied while the copy runs.  It is created
	# then too: a table the stream has left unpolled for longer than the
	# retention can no longer be added to the stream's publication.
	@offsets = subscribe('wait', 'tab_busy');
	wait_ready('tab_busy', 60) or die 'tab_busy did not synchronize';
	pub_query(q{
		CREATE TABLE tab_wait (a int PRIMARY KEY, s float8);
		INSERT INTO tab_wait VALUES (1, 4);
		ALTER PUBLICATION pub_wait ADD TABLE tab_wait;
	});
	sub_query('ALTER SUBSCRIPTION sub_wait REFRESH PUBLICATION');
	my @copying = copy_started('tab_wait');
	pub_query('INSERT INTO tab_busy VALUES (1, 20)');
	$ready = wait_ready('tab_wait', 90);
	# The apply slot can lose tab_wait too: added to the publication
	# mid-stream, tab_wait has been seen to go unpolled for longer than the
	# retention, and the tserver's check for unpolled tablets then drops it
	# from the stream, which can no longer be streamed from.
	my $caught_up = eval { $node_publisher->wait_for_catchup('sub_wait'); 1 };
	note("window 2: $@") unless $caught_up;
	TODO:
	{
		local $TODO =
		  'the apply slot loses a table added to its publication mid-stream if the table goes unpolled for longer than the intent retention';
		ok($caught_up, 'window 2: the apply slot catches up');
	}
	SKIP:
	{
		skip 'the apply slot was lost', 1 unless $caught_up;
		same_rows('tab_wait');
	}
	($lines) = dropped('wait', @offsets);
	(undef, $starts) = dropped('wait', @copying);
	note('window 2 dropped: ' . (split /\n/, $lines)[0]) if $lines ne '';
	note("window 2: $starts worker starts since the COPY");
	TODO:
	{
		# As in window 1: the sync's first stream from its slot fails on the
		# unqualified sys catalog tablet, and every retry fails the same way.
		local $TODO = 'a tablesync slot expires in SYNCWAIT longer than its retention';
		ok($ready, 'window 2: the table synchronizes');
		is($lines, '', 'window 2: no slot expired and no connection dropped');
		is($starts, 0, 'window 2: no worker restarted');
	}
	if ($caught_up)
	{
		unsubscribe('wait');
	}
	else
	{
		# DROP SUBSCRIPTION would drop the lost slot itself and fail with it,
		# so the slot is dropped apart, and a failure only noted.
		sub_query('ALTER SUBSCRIPTION sub_wait DISABLE');
		sub_query('ALTER SUBSCRIPTION sub_wait SET (slot_name = NONE)');
		sub_query('DROP SUBSCRIPTION sub_wait');
		eval {
			$node_publisher->poll_query_until('postgres',
				q{SELECT NOT EXISTS (SELECT 1 FROM pg_replication_slots
				  WHERE slot_name = 'sub_wait' AND active)});
			pub_query(q{SELECT pg_drop_replication_slot('sub_wait')});
			1;
		} or note("window 2: could not drop the slot sub_wait: $@");
		pub_query('DROP PUBLICATION pub_wait');
	}

	set_retention(28800000);
	$retention_lowered = 0;
}

# Window 3: the publisher's wal_sender_timeout is low.  The subscriber
# confirms between remote transactions every wal_receiver_status_interval, and
# that is lowered with it, at the defaults' ratio, so that only a worker that
# reads nothing at all can fail.
my $sender_timeout = set_sender_timeout('5s');
$node_subscriber->append_conf('postgresql.conf', 'wal_receiver_status_interval = 1s');
$node_subscriber->reload;
note("window 3: wal_sender_timeout = $sender_timeout, wal_receiver_status_interval = "
	  . sub_query('SHOW wal_receiver_status_interval'));

# A COPY of three rows of 4s; the rows inserted during it are the catch-up,
# eight transactions of 1s each, while the apply worker waits for SYNCDONE.
pub_query('INSERT INTO tab_catch SELECT g, 4 FROM generate_series(1, 3) g');
my @offsets = subscribe('catch', 'tab_catch');
my @copying = copy_started('tab_catch');
pub_query(join('', map { "INSERT INTO tab_catch VALUES ($_, 1);\n" } 4 .. 11));
ok(wait_ready('tab_catch', 90), 'window 3: the table synchronizes');
$node_publisher->wait_for_catchup('sub_catch');
same_rows('tab_catch');
my ($lines) = dropped('catch', @offsets);
my (undef, $starts) = dropped('catch', @copying);
note("window 3 dropped:\n$lines") if $lines ne '';
TODO:
{
	# The publisher logs "terminating walsender process due to replication
	# timeout" for the apply worker's walsender, and the apply worker, once
	# the sync reaches SYNCDONE, "could not receive data from WAL stream" and
	# restarts.  The table is synchronized all the same.
	local $TODO = 'the apply worker sends no feedback while it waits for SYNCDONE';
	is($lines, '', 'window 3: no connection dropped');
	is($starts, 0, 'window 3: no worker restarted');
}
unsubscribe('catch');

set_sender_timeout($old_sender_timeout);
$node_subscriber->append_conf('postgresql.conf',
	"wal_receiver_status_interval = $old_status_interval");
$node_subscriber->reload;

done_testing();
