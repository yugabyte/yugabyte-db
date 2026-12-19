# Copyright (c) YugabyteDB, Inc.

# What apply batching (yb_subscription_apply_buffer_writes and grouping) keeps
# and what it changes, for what runs or is checked during apply.  See
# architecture/design/yb-logical-replication-apply-batching-semantics.md.
#
# Plain assertions are behavior batching keeps.  TODO blocks are upstream
# behavior batching changes: they "fail" (reported as TODO) while batching
# groups the remote transactions, and pass with
# yb_subscription_apply_batch_max_txns = 1.
#
# Each case's transactions follow a gate row whose trigger on the subscriber
# reads a table, which fixes the batch's read point, and then sleeps, so that a
# local session can commit while the batch is open; see publish_backlog for
# why the backlog is built with the subscription disabled.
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

my $max_txns = $ENV{YB_TAP_BATCH_MAX_TXNS} // 20;
$node_subscriber->append_conf(
	'postgresql.conf', qq{
yb_subscription_apply_batch_max_txns = $max_txns
yb_subscription_apply_batch_max_delay_ms = 20000
yb_subscription_apply_prefetch_max_rows = 1024
});
if ($node_subscriber->safe_psql('postgres',
		"SELECT coalesce(current_setting('yb_subscription_apply_batch_max_txns', true), '')")
	ne $max_txns)
{
	plan skip_all => 'cannot set the batching limits on the subscriber';
}

my $sub = 'tap_sub_semantics';

sub warm_up
{
	$node_publisher->safe_psql('postgres',
		"INSERT INTO tab_warm DEFAULT VALUES;\n" x $max_txns);
	$node_publisher->wait_for_catchup($sub);
}

sub worker_pid
{
	return $node_subscriber->safe_psql('postgres',
		"SELECT pid FROM pg_stat_subscription WHERE subname = '$sub' AND relid IS NULL");
}

sub sub_query
{
	my ($sql) = @_;
	return $node_subscriber->safe_psql('postgres', $sql);
}

# Poll $cond for up to $secs seconds; true if it held.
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

sub wait_for_worker
{
	my $pid = '';
	wait_until(sub { $pid = worker_pid(); return $pid ne ''; }, 60)
	  or die 'the apply worker did not start';
	return $pid;
}

# Queue $sql's transactions behind a $secs sleep on the subscriber, and return
# the pid of the worker that will apply them.
#
# The backlog is built with the subscription disabled.  A live PostgreSQL
# walsender sends a keepalive each time it catches up with the publisher's WAL
# while the subscriber has not confirmed what it sent (walsender.c,
# WalSndWaitForWal), and a keepalive between remote transactions closes the
# batch, so statements committed one by one would mostly land in batches of
# one.  Sent from a backlog they arrive back to back.  The enable restarts the
# worker into its warm-up, which the first $max_txns + 1 transactions take.
my $gate = 0;
sub publish_backlog
{
	my ($sql, $secs, $gate_prefix) = @_;
	$secs //= 3;
	$gate_prefix //= '';
	$gate++;
	sub_query("ALTER SUBSCRIPTION $sub DISABLE");
	wait_until(sub { worker_pid() eq '' }, 60)
	  or die 'the apply worker did not stop';
	$node_publisher->safe_psql('postgres',
		"INSERT INTO tab_warm DEFAULT VALUES;\n" x ($max_txns + 1)
		  . "BEGIN;\n$gate_prefix\nINSERT INTO tab_gate VALUES ($gate, $secs);\nCOMMIT;\n"
		  . $sql);
	sub_query("ALTER SUBSCRIPTION $sub ENABLE");
	return wait_for_worker();
}

# Wait until the worker sleeps in the gate trigger: the batch is open and has
# its read point.
sub wait_in_gate
{
	my $pid = worker_pid();
	wait_until(
		sub {
			sub_query("SELECT count(*) FROM pg_stat_activity WHERE pid = $pid"
				  . " AND wait_event = 'PgSleep'") eq '1';
		},
		60) or die 'the apply worker did not reach the gate';
}

$node_publisher->safe_psql('postgres', q{
	CREATE TABLE tab_warm (a serial PRIMARY KEY);
	CREATE TABLE tab_gate (a int PRIMARY KEY, s float8);
	CREATE TABLE fk_p (id int PRIMARY KEY);
	CREATE TABLE fk_c (id int PRIMARY KEY, pid int);
	CREATE TABLE tab_set (a int PRIMARY KEY, b text);
	CREATE TABLE tab_vis (a int PRIMARY KEY);
	CREATE TABLE tab_a (a int PRIMARY KEY);
	CREATE TABLE tab_b (k int PRIMARY KEY, v int);
	INSERT INTO tab_b VALUES (1, 1), (2, 2);
	CREATE TABLE tab_u (id int PRIMARY KEY, u int UNIQUE);
	INSERT INTO tab_u VALUES (1, 10), (2, 20);
	CREATE TABLE tab_tr (a int PRIMARY KEY);
	CREATE TABLE tab_lw (id int PRIMARY KEY, v int);
	INSERT INTO tab_lw VALUES (1, 0), (2, 0);
	CREATE TABLE tab_now (a int PRIMARY KEY);
	CREATE TABLE tab_ix (id int PRIMARY KEY, v int);
	INSERT INTO tab_ix VALUES (1, 0), (2, 0), (3, 0), (4, 0), (5, 0), (6, 0), (7, 0), (8, 0), (9, 0);
	CREATE PUBLICATION tap_pub_semantics FOR TABLE tab_warm, tab_gate, fk_p, fk_c,
	  tab_set, tab_vis, tab_a, tab_b, tab_u, tab_tr, tab_lw, tab_now, tab_ix;
});

# Subscriber-only state: cfg is read by triggers and local sessions change it.
$node_subscriber->safe_psql('postgres', q{
	CREATE TABLE tab_warm (a serial PRIMARY KEY);
	CREATE TABLE cfg (id int PRIMARY KEY, val int);
	INSERT INTO cfg VALUES (1, 1);

	CREATE TABLE tab_gate (a int PRIMARY KEY, s float8);
	CREATE FUNCTION tab_gate_sleep() RETURNS trigger LANGUAGE plpgsql AS $$
	BEGIN
		PERFORM count(*) FROM public.cfg;
		PERFORM pg_sleep(NEW.s);
		RETURN NEW;
	END $$;
	CREATE TRIGGER tab_gate_sleep BEFORE INSERT ON tab_gate
	  FOR EACH ROW EXECUTE FUNCTION tab_gate_sleep();
	ALTER TABLE tab_gate ENABLE ALWAYS TRIGGER tab_gate_sleep;

	-- YB has no CREATE CONSTRAINT TRIGGER, so the deferred triggers that can
	-- fire in apply are a deferred foreign key's, once enabled ALWAYS.
	CREATE TABLE fk_p (id int PRIMARY KEY);
	CREATE TABLE fk_c (id int PRIMARY KEY,
					   pid int REFERENCES fk_p DEFERRABLE INITIALLY DEFERRED);
	DO $$
	DECLARE t name;
	BEGIN
		FOR t IN SELECT tgname FROM pg_trigger WHERE tgrelid = 'fk_c'::regclass LOOP
			EXECUTE format('ALTER TABLE fk_c ENABLE ALWAYS TRIGGER %I', t);
		END LOOP;
	END $$;
	CREATE TABLE tab_set (a int PRIMARY KEY, b text, seen text);
	CREATE FUNCTION tab_set_trig() RETURNS trigger LANGUAGE plpgsql AS $$
	BEGIN
		IF NEW.b = 'set' THEN
			PERFORM set_config('yb_tap.marker', 'leaked', true);
		END IF;
		NEW.seen := coalesce(current_setting('yb_tap.marker', true), '');
		RETURN NEW;
	END $$;
	CREATE TRIGGER tab_set_trig BEFORE INSERT ON tab_set
	  FOR EACH ROW EXECUTE FUNCTION tab_set_trig();
	ALTER TABLE tab_set ENABLE ALWAYS TRIGGER tab_set_trig;

	CREATE TABLE tab_vis (a int PRIMARY KEY, cfg_seen int);
	CREATE FUNCTION tab_vis_trig() RETURNS trigger LANGUAGE plpgsql AS $$
	BEGIN
		NEW.cfg_seen := (SELECT val FROM public.cfg WHERE id = 1);
		RETURN NEW;
	END $$;
	CREATE TRIGGER tab_vis_trig BEFORE INSERT ON tab_vis
	  FOR EACH ROW EXECUTE FUNCTION tab_vis_trig();
	ALTER TABLE tab_vis ENABLE ALWAYS TRIGGER tab_vis_trig;

	CREATE TABLE tab_b (k int PRIMARY KEY, v int);
	CREATE INDEX tab_b_v ON tab_b (v);
	INSERT INTO tab_b VALUES (1, 1), (2, 2);
	CREATE TABLE tab_a (a int PRIMARY KEY);
	CREATE FUNCTION tab_a_trig() RETURNS trigger LANGUAGE plpgsql AS $$
	BEGIN
		UPDATE public.tab_b SET v = v + 1000 WHERE k = NEW.a;
		RETURN NULL;
	END $$;
	CREATE TRIGGER tab_a_trig AFTER INSERT ON tab_a
	  FOR EACH ROW EXECUTE FUNCTION tab_a_trig();
	ALTER TABLE tab_a ENABLE ALWAYS TRIGGER tab_a_trig;

	CREATE TABLE tab_u (id int PRIMARY KEY, u int UNIQUE);
	INSERT INTO tab_u VALUES (1, 10), (2, 20);
	CREATE TABLE tab_tr (a int PRIMARY KEY);
	CREATE TABLE tab_lw (id int PRIMARY KEY, v int, note text);
	INSERT INTO tab_lw VALUES (1, 0), (2, 0);
	CREATE TABLE tab_now (a int PRIMARY KEY, applied timestamptz DEFAULT now());
	-- Starts without the publisher's rows 1 and 2; a local session adds them.
	CREATE TABLE tab_ix (id int PRIMARY KEY, v int);
	CREATE INDEX tab_ix_v ON tab_ix (v);
	INSERT INTO tab_ix VALUES (9, 0);
});

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
$node_subscriber->safe_psql('postgres', qq{
	CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_semantics WITH (copy_data = false);
});
warm_up();

# --- Unique secondary index: a value freed and taken again, and a swap through
# a temporary value, each change its own remote transaction in one batch.
my $pid = publish_backlog(q{
	DELETE FROM tab_u WHERE id = 1;
	INSERT INTO tab_u VALUES (3, 10);
	UPDATE tab_u SET u = 30 WHERE id = 2;
	UPDATE tab_u SET u = 20 WHERE id = 3;
	UPDATE tab_u SET u = 10 WHERE id = 2;
});
$node_publisher->wait_for_catchup($sub);
is(sub_query("SELECT string_agg(id || ':' || u, ',' ORDER BY id) FROM tab_u"),
	'2:10,3:20', 'unique values freed and reused across a batch apply in order');
is(worker_pid(), $pid, 'without a worker restart');

# --- A trigger on tab_a writes a row of tab_b.  A batched lookup run started by
# the first tab_b UPDATE ends at the tab_a change, so the second tab_b UPDATE
# reads the trigger's write, and deletes the right old index entry.
$pid = publish_backlog(q{
	UPDATE tab_b SET v = 11 WHERE k = 1;
	INSERT INTO tab_a VALUES (2);
	UPDATE tab_b SET v = 7 WHERE k = 2;
});
$node_publisher->wait_for_catchup($sub);
is(sub_query("SELECT string_agg(k || ':' || v, ',' ORDER BY k) FROM tab_b"),
	'1:11,2:7', 'a trigger write between two batched lookups is seen');
is( sub_query(q{
		SET enable_seqscan = off;
		SET yb_enable_bitmapscan = off;
		SELECT coalesce(string_agg(v::text, ',' ORDER BY v), '') FROM tab_b WHERE v > 0}),
	'7,11', 'and the secondary index has no stale entry');
is(worker_pid(), $pid, 'without a worker restart');

# --- TRUNCATE in the middle of a remote transaction inside a batch.
$pid = publish_backlog(q{
	INSERT INTO tab_tr VALUES (1);
	BEGIN;
	INSERT INTO tab_tr VALUES (2);
	TRUNCATE tab_tr;
	INSERT INTO tab_tr VALUES (3);
	COMMIT;
	INSERT INTO tab_tr VALUES (4);
});
$node_publisher->wait_for_catchup($sub);
SKIP:
{
	# A YugabyteDB publisher does not replicate TRUNCATE (#29674).
	skip 'the publisher does not replicate TRUNCATE', 1
	  if $node_publisher->safe_psql('postgres', 'SELECT version()') =~ /-YB-/;
	is(sub_query("SELECT string_agg(a::text, ',' ORDER BY a) FROM tab_tr"),
		'3,4', 'TRUNCATE inside a batch removes earlier batched rows only');
}
is(worker_pid(), $pid, 'without a worker restart');

# --- now() in a subscriber-only default is the local transaction's start, so
# every remote transaction of a batch gets the same value.
publish_backlog(join('', map { "INSERT INTO tab_now VALUES ($_);\n" } 1 .. 10));
$node_publisher->wait_for_catchup($sub);
TODO:
{
	local $TODO = 'batching: now() is the batch start';
	is(sub_query("SELECT count(DISTINCT applied) FROM tab_now"),
		'10', 'each remote transaction gets its own now()');
}

# --- SET LOCAL in a trigger lasts until the end of the local transaction, so
# it leaks into later remote transactions of the same batch.
publish_backlog(q{
	INSERT INTO tab_set VALUES (1, 'set');
	INSERT INTO tab_set VALUES (2, 'x');
});
$node_publisher->wait_for_catchup($sub);
TODO:
{
	local $TODO = 'batching: transaction-scoped settings span the batch';
	is(sub_query("SELECT seen FROM tab_set WHERE a = 2"),
		'', 'a SET LOCAL of one remote transaction is gone in the next');
}

# --- A trigger reads a subscriber-only table that a local session changed
# after the batch's read point but before the trigger ran.
publish_backlog("INSERT INTO tab_vis VALUES (1);\n", 4);
wait_in_gate();
sub_query("UPDATE cfg SET val = 2 WHERE id = 1");
$node_publisher->wait_for_catchup($sub);
TODO:
{
	local $TODO = 'batching: triggers read at the batch read point';
	is(sub_query("SELECT cfg_seen FROM tab_vis WHERE a = 1"),
		'2', 'a trigger sees a local commit made before its change was applied');
}

# --- A deferred foreign key whose RI triggers are enabled ALWAYS.  Upstream
# checks it at each remote transaction's commit, and the first one inserts a
# child before its parent exists.  By default
# (yb_subscription_apply_batch_defer_checks off) a batch is not kept open past
# a remote transaction that left deferred checks pending, so they run at its
# commit, as upstream.
my $offset = -s $node_subscriber->logfile;
publish_backlog(q{
	INSERT INTO fk_c VALUES (1, 100);
	INSERT INTO fk_p VALUES (100);
});
my $failed = 0;
wait_until(
	sub {
		$failed = $node_subscriber->log_content($offset) =~ /violates foreign key constraint "fk_c_pid_fkey"/;
		return $failed
		  || sub_query("SELECT count(*) FROM fk_p WHERE id = 100") eq '1';
	},
	60);
ok($failed, 'a deferred foreign key is checked at each remote transaction\'s commit');
# Let the apply go on either way.
sub_query("ALTER TABLE fk_c DISABLE TRIGGER ALL");
$node_publisher->wait_for_catchup($sub);
is(sub_query("SELECT (SELECT count(*) FROM fk_c) || '/' || (SELECT count(*) FROM fk_p)"),
	'1/1', 'both foreign key changes are applied');

# The same with yb_subscription_apply_batch_defer_checks on: the batch runs
# its deferred checks once, at its commit, after the second remote transaction
# has inserted the parent.
$node_subscriber->append_conf('postgresql.conf',
	'yb_subscription_apply_batch_defer_checks = on');
sub_query(q{DO $$
	DECLARE t name;
	BEGIN
		FOR t IN SELECT tgname FROM pg_trigger WHERE tgrelid = 'fk_c'::regclass LOOP
			EXECUTE format('ALTER TABLE fk_c ENABLE ALWAYS TRIGGER %I', t);
		END LOOP;
	END $$});
$offset = -s $node_subscriber->logfile;
publish_backlog(q{
	INSERT INTO fk_c VALUES (2, 200);
	INSERT INTO fk_p VALUES (200);
});
$failed = 0;
wait_until(
	sub {
		$failed = $node_subscriber->log_content($offset) =~ /violates foreign key constraint "fk_c_pid_fkey"/;
		return $failed
		  || sub_query("SELECT count(*) FROM fk_p WHERE id = 200") eq '1';
	},
	60);
TODO:
{
	local $TODO = 'batching: with defer_checks, deferred triggers fire once, at the batch commit';
	ok($failed, 'with defer_checks on, the foreign key is checked at each remote commit');
}
sub_query("ALTER TABLE fk_c DISABLE TRIGGER ALL");
$node_publisher->wait_for_catchup($sub);
is(sub_query("SELECT (SELECT count(*) FROM fk_c) || '/' || (SELECT count(*) FROM fk_p)"),
	'2/2', 'and both changes are applied once it is out of the way');
$node_subscriber->append_conf('postgresql.conf',
	'yb_subscription_apply_batch_defer_checks = off');

# --- A local session commits a write to a row the batch writes later, after
# the batch's read point.  Upstream (READ COMMITTED, one local transaction per
# remote one) the replicated write simply lands after it.  Under REPEATABLE
# READ the batch fails and is retried in batches from one transaction, also
# when the local write is to a subscriber-only column the publisher never
# sends.
for my $case ([ 'v', 1 ], [ 'note', 2 ])
{
	my ($col, $id) = @$case;
	$offset = -s $node_subscriber->logfile;
	$pid = publish_backlog("UPDATE tab_lw SET v = 50 WHERE id = $id;\n", 4);
	wait_in_gate();
	my $val = $col eq 'v' ? '7' : q{'local'};
	sub_query("UPDATE tab_lw SET $col = $val WHERE id = $id");
	my $t0 = time();
	$node_publisher->wait_for_catchup($sub);
	diag(sprintf("local write to %s: caught up %.1f s after it", $col, time() - $t0));
	is(sub_query("SELECT v FROM tab_lw WHERE id = $id"),
		'50', "the replicated write lands after a local write to $col");
	TODO:
	{
		local $TODO = 'batching: REPEATABLE READ conflict with a local writer';
		is(worker_pid(), $pid,
			"a local write to $col of a batched row does not restart the worker");
	}
	my $log = $node_subscriber->log_content($offset);
	diag("batch fallback logged: "
		  . ($log =~ /(will apply the transactions after \S+ again, in batches from one transaction.*\n.*DETAIL:.*)/ ? $1 : 'no'));
}

# --- A local session inserts the rows a batch then updates and deletes, after
# the batch's read point.  Upstream's lookup sees the latest committed row and
# applies both.  The batch's lookup (the table has a secondary index, so it
# reads) does not see them and finds no row.  With batched lookups (phase 3)
# and without; and with the batch having read from tab_ix before the local
# insert, as an earlier change of the batch to the same table would (an UPDATE
# of row 9 in the gate's transaction).  The outcome turns on that: YB raises
# "Restart read required" when a transaction first reads a tablet after a
# newer write landed there, and the batch is applied again in batches from one
# transaction, ending as upstream; but it serves its old read point without
# error from a tablet it has already read, and the UPDATE is skipped as
# update_missing, as an unbatched transaction at that read point would skip
# it.  The DELETE writes without reading the row, so it applies.
$node_publisher->safe_psql('postgres', 'INSERT INTO tab_ix VALUES (10, 0), (11, 0)');
$node_publisher->wait_for_catchup($sub);
sub_query('DELETE FROM tab_ix WHERE id IN (10, 11)');
for my $case ([ 1024, 1, 0 ], [ 0, 3, 0 ], [ 1024, 5, 1 ], [ 0, 7, 1 ])
{
	my ($prefetch, $id, $touched) = @$case;
	my $id2 = $id + 1;
	$node_subscriber->append_conf('postgresql.conf',
		"yb_subscription_apply_prefetch_max_rows = $prefetch");
	$offset = -s $node_subscriber->logfile;
	$pid = publish_backlog(qq{
		UPDATE tab_ix SET v = 50 WHERE id = $id;
		DELETE FROM tab_ix WHERE id = $id2;
	}, 4, $touched ? "UPDATE tab_ix SET v = v + 1 WHERE id = 9;" : '');
	wait_in_gate();
	sub_query("INSERT INTO tab_ix VALUES ($id, 5), ($id2, 5)");
	$node_publisher->wait_for_catchup($sub);
	my $got = sub_query("SELECT coalesce(string_agg(id || ':' || v, ',' ORDER BY id), '') "
		  . "FROM tab_ix WHERE id IN ($id, $id2)");
	my $label = "prefetch_max_rows $prefetch, tablet read first $touched";
	my $log = $node_subscriber->log_content($offset);
	if ($touched)
	{
		TODO:
		{
			local $TODO = 'batching: lookups read at the batch read point, missing local inserts';
			is($got, "$id:50",
				"$label: an UPDATE and a DELETE apply to rows a local session inserted first");
		}
		is($got, "$id:5", "$label: the UPDATE is skipped and the DELETE applies");
		like($log, qr/conflict=update_missing/, "$label: the UPDATE is logged as update_missing");
		is(worker_pid(), $pid, "$label: without a worker restart");
	}
	else
	{
		is($got, "$id:50",
			"$label: an UPDATE and a DELETE apply to rows a local session inserted first");
		TODO:
		{
			local $TODO = 'batching: lookups read at the batch read point, missing local inserts';
			is(worker_pid(), $pid, "$label: without a worker restart");
		}
	}
	diag("$label: tab_ix rows $got; batch fallback: "
		  . ($log =~ /The batched attempt failed: (.*)/ ? $1 : 'none'));
}
$node_subscriber->append_conf('postgresql.conf',
	'yb_subscription_apply_prefetch_max_rows = 1024');

# --- The same ten single-row transactions from a live publisher, each
# committed while the subscriber sleeps on a gate row.  The walsender sends a
# keepalive each time it catches up, so between most of them; a keepalive that
# asks for no reply must not close the batch.
warm_up();
$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_gate VALUES (1000, 3);\n"
	  . join('', map { "INSERT INTO tab_now VALUES ($_);\n" } 101 .. 110));
$node_publisher->wait_for_catchup($sub);
cmp_ok(sub_query("SELECT count(DISTINCT applied) FROM tab_now WHERE a > 100"),
	'<=', 3, 'ten transactions from a live publisher share a batch');

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");

done_testing();
