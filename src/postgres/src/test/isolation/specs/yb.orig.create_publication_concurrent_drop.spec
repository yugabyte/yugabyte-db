# CREATE PUBLICATION ... FOR ALL TABLES racing a DROP TABLE (GH #40386).
#
# YSQL used to open every table while listing the tables of a FOR ALL TABLES
# publication. That waited for the dropper's lock and then failed with "could
# not open relation with OID" once the drop committed.
#
# With yb_cdcsdk_stream_tables_without_primary_key on (the default), no table
# is opened, so CREATE PUBLICATION does not wait. With it off, each table is
# opened to check for a primary key: CREATE PUBLICATION waits for the drop,
# then skips the dropped table.

setup
{
  CREATE TABLE t_drop (id int PRIMARY KEY);
  CREATE TABLE t_keep (id int PRIMARY KEY);
  CREATE TABLE t_no_pk (id int);
}

teardown
{
  DROP PUBLICATION IF EXISTS p;
  DROP TABLE IF EXISTS t_drop, t_keep, t_no_pk;
}

session s1
step s1_begin		{ BEGIN ISOLATION LEVEL READ COMMITTED; }
step s1_drop		{ DROP TABLE t_drop; }
step s1_commit		{ COMMIT; }
step s1_rollback	{ ROLLBACK; }

session s2
step s2_pk_required	{ SET yb_cdcsdk_stream_tables_without_primary_key = false; }
step s2_create_pub	{ CREATE PUBLICATION p FOR ALL TABLES; }
step s2_pub_tables
{
	SELECT tablename FROM pg_publication_tables
	WHERE pubname = 'p' ORDER BY tablename;
}

permutation s1_begin s1_drop s2_create_pub s1_commit s2_pub_tables
permutation s1_begin s1_drop s2_create_pub s1_rollback s2_pub_tables
permutation s2_pk_required s1_begin s1_drop s2_create_pub s1_commit s2_pub_tables
permutation s2_pk_required s1_begin s1_drop s2_create_pub s1_rollback s2_pub_tables
