# Copyright (c) YugabyteDB, Inc.
#
# When YB_SUBSCRIBER_CONNSTR is set, subscription TAP tests use an existing
# YugabyteDB cluster as the subscriber instead of starting one with
# initdb/pg_ctl.  When PG_PUBLISHER_CONNSTR is set, the publisher is an existing
# cluster too: YugabyteDB, or PostgreSQL started by hand.  This module patches
# Cluster->new() to return YbExternalNode for those names.

package YbSubscriptionCommon;

use strict;
use warnings;

use IPC::Run ();

# Tests that use several nodes of the same role (013_partition has two
# subscribers, 100_bugs several publishers) cannot each get their own cluster
# here, so each node gets its own database on one of the two external clusters
# instead: a subscription and a publication both live in a single database, so
# the nodes stay independent.  '' keeps the database the tests actually name
# ('postgres').  Each node maps to [cluster, database suffix].
#
# 030_origin and 100_bugs build their own topologies, with nodes that both
# publish and subscribe, so both clusters must be able to do both.  Their nodes
# alternate between the clusters, so every hop of a chain or a cycle crosses
# from one cluster to the other, except 'twoways', which subscribes to itself.
# It keeps suffix '' because it creates and names its own databases (d1, d2).
my %NODES = (
	'publisher'   => [ 'pub', '' ],
	'publisher1'  => [ 'pub', '_p1' ],
	'publisher2'  => [ 'pub', '_p2' ],
	'publisher3'  => [ 'pub', '_p3' ],
	'subscriber'  => [ 'sub', '' ],
	'subscriber1' => [ 'sub', '_s1' ],
	'subscriber2' => [ 'sub', '_s2' ],
	'subscriber3' => [ 'sub', '_s3' ],
	# 030_origin: A <-> B, C -> B.
	'node_A' => [ 'pub', '_a' ],
	'node_B' => [ 'sub', '_b' ],
	'node_C' => [ 'pub', '_c' ],
	# 100_bugs: testpublisher1 -> testpublisher_subscriber -> testsubscriber1.
	'testpublisher1'           => [ 'pub', '_tp1' ],
	'testpublisher_subscriber' => [ 'sub', '_tps' ],
	'testsubscriber1'          => [ 'pub', '_ts1' ],
	'twoways'                  => [ 'sub', '' ]);

# Databases a test creates for itself under fixed names, so a run that died
# before dropping them would make the next run's CREATE DATABASE fail.
my %TEST_OWN_DBS = (
	'011_generated.pl' => { sub => ['test_pgc_true'] },
	'100_bugs.pl' => { pub => ['regress_db'], sub => [ 'd1', 'd2' ] });

# Database the tests connect to, and therefore the one we reset.
my $TEST_DB = 'postgres';

sub _psql_path
{
	my ($role) = @_;
	return $role eq 'pub'
	  ? ($ENV{PG_PUBLISHER_PSQL_PATH} || 'psql')
	  : ($ENV{YB_YSQLSH_PATH} || 'ysqlsh');
}

sub _base_connstr
{
	my ($role) = @_;
	return $role eq 'pub'
	  ? $ENV{PG_PUBLISHER_CONNSTR}
	  : $ENV{YB_SUBSCRIBER_CONNSTR};
}

# Database used to run DROP/CREATE DATABASE, which cannot run inside the
# database being dropped.
sub _admin_db
{
	my ($role) = @_;
	return 'template1' if $role eq 'pub';

	my $conn = $ENV{YB_SUBSCRIBER_CONNSTR} || '';
	my $db = ($conn =~ /\bdbname=(\S+)/) ? $1 : 'yugabyte';
	# The connstr may already point at the database we are about to drop.
	$db = 'yugabyte' if $db eq $TEST_DB;
	return $db;
}

sub _conn_with_db
{
	my ($conn, $db) = @_;
	$conn = '' unless defined $conn;
	$conn =~ s/\bdbname=\S+//g;
	$conn =~ s/^\s+|\s+$//g;
	return ($conn ne '' ? "$conn " : '') . "dbname=$db";
}

# Errors are deliberately ignored: these run against whatever a previous test
# left behind, so "database does not exist" and friends are expected.
sub _run_sql
{
	my ($role, $db, $sql) = @_;
	my $psql = _psql_path($role);
	my $conn = _conn_with_db(_base_connstr($role), $db);
	my ($out, $err);
	eval {
		IPC::Run::run([ $psql, '-XAtq', '-d', $conn, '-f', '-' ],
			'<', \$sql, '>', \$out, '2>', \$err);
	};
	$out = '' unless defined $out;
	$err = '' unless defined $err;
	return wantarray ? ($out, $err) : $out;
}

sub _bail_out
{
	my ($msg) = @_;
	# A psql error spans lines, and BAIL_OUT takes one.
	$msg =~ s/\s+/ /g;
	require Test::More;
	Test::More->builder->BAIL_OUT($msg);
}

sub _existing_test_dbs
{
	my ($role) = @_;
	my $out = _run_sql($role, _admin_db($role),
		"SELECT datname FROM pg_database WHERE datname LIKE '$TEST_DB%'");
	return grep { $_ ne '' } split /\n/, $out;
}

# Subscriptions must go before anything else.  A YugabyteDB DROP DATABASE skips
# upstream's check for subscriptions, so one left in a dropped database stays in
# the shared catalog, where no DROP SUBSCRIPTION can reach it
# (_delete_orphaned_subscriptions).  The publisher's slot has to be released
# (slot_name = NONE) because the subscription cannot drop a slot it can no
# longer reach.
#
# The reset runs as a superuser, and takes the subscription over first.  With a
# table not yet ready, DROP SUBSCRIPTION connects to the publisher to drop its
# tablesync slots, and for a non-superuser owner that requires a password
# (027_nosuperuser's regression_sub, once its owner loses superuser).
sub _drop_subscriptions
{
	my ($role, $db) = @_;
	# pg_subscription is a shared catalog, but DROP SUBSCRIPTION only reaches
	# the current database, so an unscoped list would try to drop other
	# databases' subscriptions and leave this one's behind.
	my $list_sql = 'SELECT subname FROM pg_subscription
		 WHERE subdbid = (SELECT oid FROM pg_database
		                  WHERE datname = current_database())';
	my $out = _run_sql($role, $db, $list_sql);
	my %errs;
	for my $sub (grep { $_ ne '' } split /\n/, $out)
	{
		_run_sql($role, $db, qq{ALTER SUBSCRIPTION "$sub" OWNER TO CURRENT_USER;});
		_run_sql($role, $db, qq{ALTER SUBSCRIPTION "$sub" DISABLE;});
		_run_sql($role, $db, qq{ALTER SUBSCRIPTION "$sub" SET (slot_name = NONE);});
		(undef, $errs{$sub}) = _run_sql($role, $db, qq{DROP SUBSCRIPTION "$sub";});
	}

	my @left = grep { $_ ne '' } split /\n/, _run_sql($role, $db, $list_sql);
	_bail_out("subscriptions still on $role/$db after reset: "
		  . join('; ', map { "$_: " . ($errs{$_} // '') =~ s/\s+$//r } @left))
	  if @left;
	return;
}

# A YugabyteDB subscription whose database is gone can no longer be dropped, and
# it keeps its owner from being dropped, so every later run would stop in
# _drop_test_roles.  Delete its rows from the shared catalogs instead, as DROP
# SUBSCRIPTION would: pg_subscription, and its owner in pg_shdepend.  Its
# origins go in _drop_orphaned_origins.  PostgreSQL refuses to drop a database
# that has subscriptions, so there is nothing to do there.
sub _delete_orphaned_subscriptions
{
	my ($role) = @_;
	my $db = _admin_db($role);
	my $orphaned = 'subdbid NOT IN (SELECT oid FROM pg_database)';
	my $list_sql = "SELECT subname FROM pg_subscription WHERE $orphaned";
	return if _run_sql($role, $db, $list_sql) !~ /\S/;

	my (undef, $err) = _run_sql($role, $db, <<"SQL");
SET yb_non_ddl_txn_for_sys_tables_allowed = on;
BEGIN;
DELETE FROM pg_shdepend WHERE classid = 'pg_subscription'::regclass
	AND objid IN (SELECT oid FROM pg_subscription WHERE $orphaned);
DELETE FROM pg_subscription WHERE $orphaned;
COMMIT;
SQL

	my $left = _run_sql($role, $db, $list_sql);
	_bail_out("subscriptions of dropped databases still on $role after reset,"
		  . " recreate the cluster: $left: $err")
	  if $left =~ /\S/;
	return;
}

# A transaction left prepared by a test that died holds its xid for as long as
# the cluster lives, and that blocks DROP DATABASE as well as every later
# CREATE_REPLICATION_SLOT, which waits for all running transactions to finish.
# One dead two-phase test would otherwise hang the whole rest of the suite.
sub _rollback_prepared
{
	my ($role, $db) = @_;
	my $out = _run_sql($role, $db,
		'SELECT gid FROM pg_prepared_xacts WHERE database = current_database()');
	for my $gid (grep { $_ ne '' } split /\n/, $out)
	{
		$gid =~ s/'/''/g;
		_run_sql($role, $db, qq{ROLLBACK PREPARED '$gid';});
	}
	return;
}

# Empty a database instead of recreating it, for a cluster that is not ours: a
# publisher we did not start may hold state we should not destroy wholesale, and
# DROP DATABASE fails there whenever any other session is still connected - a
# failure that is invisible, because errors are ignored here by design.  The
# recreated public schema is given PostgreSQL's default owner and ACL so that
# permission tests (027_nosuperuser) see what a fresh database would give them.
# Database-level settings go too, since they outlive the schemas: 230 sets
# wal_sender_timeout with ALTER DATABASE, and a run that died before resetting
# it would leave every later test with a 3s timeout.
sub _clean_db_contents
{
	my ($role, $db) = @_;

	_run_sql($role, $db, <<"SQL");
DO \$\$
DECLARE
	obj text;
BEGIN
	FOR obj IN SELECT pubname FROM pg_publication LOOP
		EXECUTE format('DROP PUBLICATION %I', obj);
	END LOOP;
	FOR obj IN SELECT nspname FROM pg_namespace
	           WHERE nspname NOT LIKE 'pg\\_%' AND nspname <> 'information_schema'
	LOOP
		EXECUTE format('DROP SCHEMA %I CASCADE', obj);
	END LOOP;
END \$\$;
CREATE SCHEMA public;
ALTER SCHEMA public OWNER TO pg_database_owner;
GRANT USAGE ON SCHEMA public TO PUBLIC;
DO \$\$
BEGIN
	EXECUTE format('ALTER DATABASE %I RESET ALL', current_database());
END \$\$;
SQL
	return;
}

# Dropping a subscription leaves nothing behind normally, but one that was cut
# off from its database (a crash mid-DROP, or DROP DATABASE that got through)
# leaves its origins in pg_replication_origin forever.  That catalog is shared,
# so 001_rep_changes' "SELECT count(*) FROM pg_replication_origin" sees them from
# any database and fails.  Origins can be dropped by name from anywhere, unlike
# the subscription itself, so clear the ones with no subscription left.
sub _drop_orphaned_origins
{
	my ($role, $db) = @_;
	_run_sql($role, $db,
		# CASE, not AND: AND does not keep the cast from running on a name the
		# pattern rejects, and one bad cast fails the whole statement.
		"SELECT pg_replication_origin_drop(roname) FROM pg_replication_origin
		  WHERE CASE WHEN roname ~ '^pg_[0-9]+(_|\$)'
		             THEN split_part(roname, '_', 2)::oid
		                  NOT IN (SELECT oid FROM pg_subscription)
		        END");
	return;
}

# pg_drop_replication_slot refuses a slot that is still active, and _run_sql
# swallows the error, so the old one-shot drop silently did nothing whenever a
# test died with its walsender still attached - and _drop_subscriptions has
# already set slot_name = NONE by then, so nothing else will ever reclaim it.
# Every later test that wants the same slot name then fails at
# CREATE_REPLICATION_SLOT with "already exists", which is how one slow test
# takes unrelated ones down with it.
#
# So detach the walsender first, and retry: the slot stays active until that
# backend actually exits.  Still scoped to this database, because the publisher
# may be shared and dropping someone else's slots would break them.
sub _drop_slots
{
	my ($role, $db) = @_;
	my $admin = _admin_db($role);

	for my $attempt (1 .. 10)
	{
		my $out = _run_sql($role, $admin,
			"SELECT slot_name FROM pg_replication_slots WHERE database = '$db'");
		return unless grep { $_ ne '' } split /\n/, $out;

		_run_sql($role, $admin,
			"SELECT pg_terminate_backend(active_pid) FROM pg_replication_slots
			 WHERE database = '$db' AND active_pid IS NOT NULL");
		# Attempt every slot rather than only the ones currently inactive: the
		# flag clears a moment after the backend goes, and errors here are
		# ignored anyway, so filtering only loses races.
		_run_sql($role, $admin,
			"SELECT pg_drop_replication_slot(slot_name) FROM pg_replication_slots
			 WHERE database = '$db'");

		sleep 1;
	}

	# Stop here rather than leave this test, and every later one that wants the
	# same slot name, to fail for no visible reason.
	my $left = _run_sql($role, $admin,
		"SELECT string_agg(slot_name, ', ') FROM pg_replication_slots WHERE database = '$db'");
	$left =~ s/\s+$//;
	_bail_out("slots still on $role/$db after reset: $left") if $left ne '';
	return;
}

sub _reset_db
{
	my ($role, $db, $drop_only) = @_;

	_drop_subscriptions($role, $db);
	_drop_orphaned_origins($role, $db);
	_rollback_prepared($role, $db);

	_drop_slots($role, $db);

	# The extra databases (_s1, _p2, ...) exist only for the tests, so those are
	# still recreated; only the database the tests actually name is emptied.
	if ($role eq 'pub' && $db eq $TEST_DB)
	{
		_clean_db_contents($role, $db);
		return;
	}

	my $sql = qq{DROP DATABASE IF EXISTS "$db";\n};
	$sql .= qq{CREATE DATABASE "$db";\n} unless $drop_only;
	_run_sql($role, _admin_db($role), $sql);
	return;
}

# Roles live in the cluster, not in a database, so recreating the database
# leaves them behind and the next run of a test that creates them fails with
# "role already exists" (027_nosuperuser).  Drop them after the databases, once
# the objects they owned are gone.  A role left behind fails a later test for a
# reason its output does not show, so stop here instead.
sub _drop_test_roles
{
	my ($role) = @_;
	my $list_sql = "SELECT rolname FROM pg_roles WHERE rolname LIKE 'regress\\_%'";
	my @roles = grep { $_ ne '' } split /\n/, _run_sql($role, _admin_db($role), $list_sql);
	return unless @roles;

	my @dbs = _existing_test_dbs($role);
	my %errs;
	for my $r (@roles)
	{
		_run_sql($role, $_, qq{DROP OWNED BY "$r" CASCADE;}) for @dbs;
		(undef, $errs{$r}) =
		  _run_sql($role, _admin_db($role), qq{DROP ROLE IF EXISTS "$r";});
	}

	my @left = grep { $_ ne '' } split /\n/, _run_sql($role, _admin_db($role), $list_sql);
	_bail_out("roles still on $role after reset: "
		  . join('; ', map { "$_: " . ($errs{$_} // '') =~ s/\s+$//r } @left))
	  if @left;
	return;
}

# Discard settings appended by whichever test ran last.  A test that dies between
# an append_conf and its reset would otherwise hand its settings to every test
# after it - and the ones tests reach for are exactly the ones that change apply
# behaviour, so the damage is silent.
sub _reset_conf
{
	my ($role) = @_;
	my $connstr =
	  $role eq 'pub' ? $ENV{PG_PUBLISHER_CONNSTR} : $ENV{YB_SUBSCRIBER_CONNSTR};
	return unless $connstr;

	my $node = YbExternalNode->new($connstr, "${role}_confreset",
		psql_path => _psql_path($role));
	$node->reset_conf;
	return;
}

# Tests built around a feature the YugabyteDB subscriber does not have, so they
# cannot pass whatever the publisher is.  Report them as skipped, before the
# reset below touches either cluster, rather than let them die part-way.  Only
# whole-file gaps belong here; a test that merely touches one gets a copy in t/
# with just that part skipped (029_on_error).
my %YB_UNSUPPORTED = (
	'002_types.pl'           => 'a PRIMARY KEY over an array type',
	'005_encoding.pl'        => 'a non-UTF8 database encoding',
	'012_collation.pl'       => 'nondeterministic collations',
	'014_binary.pl'          => 'a PRIMARY KEY over an array type',
	'021_twophase.pl'        => 'PREPARE TRANSACTION',
	'022_twophase_cascade.pl' => 'PREPARE TRANSACTION',
	'023_twophase_stream.pl' => 'PREPARE TRANSACTION',
	'034_temporal.pl'        => 'a PRIMARY KEY over a range type (temporal keys)',
	'035_conflicts.pl'       => 'conflict detection and logging, and retain_dead_tuples',
	'036_sequences.pl'       => 'sequence synchronization (PG19 sequencesync worker)');

# The same for features a YugabyteDB publisher does not have.  A test that only
# partly depends on one skips just that part in its copy in t/ (013, 028).
my %YB_PUBLISHER_UNSUPPORTED = (
	'010_truncate.pl'               => 'replicating TRUNCATE (#29674)',
	'020_messages.pl'               => 'logical decoding messages (#33188)',
	'025_rep_changes_for_schema.pl' => 'publications FOR TABLES IN SCHEMA',
	'038_walsnd_shutdown_timeout.pl' => 'a physical standby');

# A port runs as t/yb.port.NAME.pl; the tables below use upstream's NAME.pl.
my ($TEST_FILE) = $0 =~ m{([^/]+)$};
$TEST_FILE =~ s/^yb\.port\.// if defined $TEST_FILE;
{
	my $test = $TEST_FILE;
	my $reason;
	if (!defined $test)
	{
	}
	elsif ($ENV{YB_SUBSCRIBER_CONNSTR} && exists $YB_UNSUPPORTED{$test})
	{
		$reason = "the YugabyteDB subscriber does not support $YB_UNSUPPORTED{$test}";
	}
	elsif ($ENV{PG_PUBLISHER_CONNSTR}
		&& exists $YB_PUBLISHER_UNSUPPORTED{$test}
		&& _run_sql('pub', $TEST_DB, 'SELECT version()') =~ /-YB-/)
	{
		$reason =
		  "a YugabyteDB publisher does not support $YB_PUBLISHER_UNSUPPORTED{$test}";
	}
	if (defined $reason)
	{
		require Test::More;
		Test::More::plan(skip_all => $reason);
	}
}

# Order matters across nodes: every subscription anywhere has to be gone before
# the publisher's slots can be dropped, otherwise the slots are still active.
# Either cluster can hold subscriptions (030_origin's node_A).
my %own_dbs = %{ $TEST_OWN_DBS{ $TEST_FILE // '' } // {} };
for my $role ('pub', 'sub')
{
	next unless _base_connstr($role);
	_drop_subscriptions($role, $_)
	  for _existing_test_dbs($role), @{ $own_dbs{$role} // [] };
	_delete_orphaned_subscriptions($role);
}
# Otherwise a suffixed database's slots wait for a test that asks for its node
# (030, 100), and hold back the publisher's retention until then.  $TEST_DB's go
# in _reset_db below.
for my $role ('pub', 'sub')
{
	next unless _base_connstr($role);
	_drop_slots($role, $_) for grep { $_ ne $TEST_DB } _existing_test_dbs($role);
}
for my $role ('pub', 'sub')
{
	next unless _base_connstr($role);
	_reset_db($role, $_, 1) for @{ $own_dbs{$role} // [] };
}
_reset_db('pub', $TEST_DB) if $ENV{PG_PUBLISHER_CONNSTR};
_reset_db('sub', $TEST_DB) if $ENV{YB_SUBSCRIBER_CONNSTR};
_drop_test_roles('pub')    if $ENV{PG_PUBLISHER_CONNSTR};
_drop_test_roles('sub')    if $ENV{YB_SUBSCRIBER_CONNSTR};
_reset_conf('pub')         if $ENV{PG_PUBLISHER_CONNSTR};
_reset_conf('sub')         if $ENV{YB_SUBSCRIBER_CONNSTR};

# Load Cluster first so we can override its new()
use PostgreSQL::Test::Cluster;
use YbExternalNode;

my $orig_cluster_new = \&PostgreSQL::Test::Cluster::new;

no warnings 'redefine';
*PostgreSQL::Test::Cluster::new = sub {
	my ($class, $name, @rest) = @_;

	if (defined($name) && exists($NODES{$name}))
	{
		my ($role, $suffix) = @{ $NODES{$name} };
		if (_base_connstr($role))
		{
			# The extra databases are only recreated when a test actually asks
			# for the node, so single-node tests do not pay for that.
			_reset_db($role, $TEST_DB . $suffix) if $suffix ne '';
			return YbExternalNode->new(
				_base_connstr($role), $name,
				psql_path => _psql_path($role),
				db_suffix => $suffix);
		}
	}
	return $orig_cluster_new->($class, $name, @rest);
};

1;
