# Copyright (c) YugabyteDB, Inc.

# The harness's per-test log of an external server follows the server when it
# rotates to a new log file mid-test: a busy server (one at DEBUG2) fills its
# file in seconds, and a test that waits for a line written after a rotation
# must still find it at its offset.
use strict;
use warnings;
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('subscriber');
$node->init;
$node->start;

if ($node->safe_psql('postgres', "SELECT coalesce(pg_current_logfile(), '')") eq '')
{
	plan skip_all => 'the server does not log to a file';
}

my $offset = -s $node->logfile;
$node->safe_psql('postgres', q{DO $$BEGIN RAISE LOG 'yb-tap-rotation-before'; END$$});
my $before = $node->safe_psql('postgres', 'SELECT pg_current_logfile()');
$node->safe_psql('postgres', 'SELECT pg_rotate_logfile()');
$node->poll_query_until('postgres', "SELECT pg_current_logfile() <> '$before'")
  or die 'the server did not rotate its log';
$node->safe_psql('postgres', q{DO $$BEGIN RAISE LOG 'yb-tap-rotation-after'; END$$});

$node->wait_for_log(qr/yb-tap-rotation-after/, $offset);
like($node->log_content($offset),
	qr/yb-tap-rotation-before.*yb-tap-rotation-after/s,
	'lines from before and after a log rotation are both in the test log, in order');

done_testing();
