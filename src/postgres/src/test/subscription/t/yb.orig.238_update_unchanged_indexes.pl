# Copyright (c) YugabyteDB, Inc.

# A replicated UPDATE of a row the apply worker read writes only the secondary
# indexes whose columns changed, as an SQL UPDATE does, and every index ends in
# step with its table.  pggate logs each write it sends, by table: the indexes
# are DocDB tables of their own.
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

my $sub = 'tap_sub_update_indexes';
my $cols = 'id, u, k, a, b, t, flag, v';
my $table = 'CREATE TABLE tab_ix (id int PRIMARY KEY, u int, k int, a int, b int, t text, flag bool, v int)';
my $rows = q{INSERT INTO tab_ix SELECT g, g, g, g, g, 'Text' || g, g % 2 = 0, 0
	  FROM generate_series(1, 200) g};

$node_publisher->safe_psql('postgres', qq{
	$table;
	$rows;
	CREATE PUBLICATION tap_pub_update_indexes FOR TABLE tab_ix;
});
$node_subscriber->safe_psql('postgres', qq{
	$table;
	$rows;
	CREATE UNIQUE INDEX tab_ix_u ON tab_ix (u);
	CREATE INDEX tab_ix_k ON tab_ix (k);
	CREATE INDEX tab_ix_a ON tab_ix (a) INCLUDE (b);
	CREATE INDEX tab_ix_lower ON tab_ix (lower(t));
	CREATE INDEX tab_ix_part ON tab_ix (k) WHERE flag;
});

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
$node_subscriber->safe_psql('postgres', qq{
	CREATE SUBSCRIPTION $sub CONNECTION '$publisher_connstr'
	  PUBLICATION tap_pub_update_indexes WITH (copy_data = false);
});
$node_subscriber->wait_for_subscription_sync($node_publisher, $sub);

sub rows
{
	my ($node, $where, $settings) = @_;
	return $node->safe_psql('postgres', ($settings // '') . qq{
		SELECT string_agg(row($cols)::text, ',' ORDER BY id) FROM tab_ix WHERE $where});
}

# Each index read on its own, against the table read without indexes.
sub check_indexes
{
	my ($what) = @_;
	my $by_index = q{
		SET enable_seqscan = off;
		SET yb_enable_bitmapscan = off;
	};
	my $no_index = q{
		SET enable_indexscan = off;
		SET enable_indexonlyscan = off;
		SET yb_enable_bitmapscan = off;
	};
	is(rows($node_subscriber, 'true'), rows($node_publisher, 'true'),
		"$what: the table matches the publisher");
	for my $where ('u > -1000000', 'k > -1000000', 'a > -1000000',
		"lower(t) > ''", 'flag AND k > -1000000')
	{
		is(rows($node_subscriber, $where, $by_index),
			rows($node_subscriber, $where, $no_index),
			"$what: the index for $where matches the table");
	}
}

# The apply worker reads the setting when it reloads its configuration, before
# it applies the next change.
$node_subscriber->append_conf('postgresql.conf', 'yb_debug_log_docdb_requests = on');

my $offset = -s $node_subscriber->logfile;
$node_publisher->safe_psql('postgres',
	join('', map { "UPDATE tab_ix SET v = v + 100 WHERE id = $_;\n" } 101 .. 150));
$node_publisher->wait_for_catchup($sub);
my $log = $node_subscriber->log_content($offset);
like($log, qr/operation on table tab_ix\b/, 'the table writes are logged');
unlike($log, qr/operation on table tab_ix_/,
	'an update of an unindexed column writes no index');

$offset = -s $node_subscriber->logfile;
$node_publisher->safe_psql('postgres',
	join('', map { "UPDATE tab_ix SET b = b + 100 WHERE id = $_;\n" } 151 .. 160));
$node_publisher->wait_for_catchup($sub);
$log = $node_subscriber->log_content($offset);
like($log, qr/operation on table tab_ix_a\b/,
	'an update of an INCLUDE column writes its index');
unlike($log, qr/operation on table tab_ix_(u|k|lower|part)\b/,
	'and no other');

$node_subscriber->append_conf('postgresql.conf', 'yb_debug_log_docdb_requests = off');
check_indexes('updates of unindexed and INCLUDE columns');

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION $sub");

done_testing();
