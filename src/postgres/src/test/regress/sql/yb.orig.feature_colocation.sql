--
-- Colocation
--

-- CREATE TABLE on non-colocated database

CREATE TABLE tab_colo (a INT) WITH (colocation = true);
CREATE TABLE tab_noco (a INT) WITH (colocation = false);
DROP TABLE tab_noco;

-- CREATE DATABASE colocated

CREATE DATABASE colocation_test colocation = true;
\c colocation_test
CREATE TABLE e (id int PRIMARY KEY, first_name TEXT) WITH (colocation = true) SPLIT INTO 10 TABLETS;

-- CREATE TABLE

CREATE TABLE tab_nonkey (a INT);
\d tab_nonkey
CREATE TABLE tab_key (a INT PRIMARY KEY);
\d tab_key
CREATE TABLE tab_range (a INT, PRIMARY KEY (a ASC));
CREATE TABLE tab_range_nonkey (a INT, b INT, PRIMARY KEY (a ASC));
-- opt out of using colocated tablet
CREATE TABLE tab_nonkey_noco (a INT) WITH (colocation = false);
-- colocated tables with no primary keys should not be hash partitioned
CREATE TABLE split_table ( a integer, b text ) SPLIT INTO 4 TABLETS;
-- multi column primary key table
CREATE TABLE tab_range_range (a INT, b INT, PRIMARY KEY (a, b DESC));
CREATE TABLE tab_range_colo (a INT, PRIMARY KEY (a ASC)) WITH (colocation = true);

INSERT INTO tab_range (a) VALUES (0), (1), (2);
INSERT INTO tab_range (a, b) VALUES (0, '0'); -- fail
INSERT INTO tab_range_nonkey (a, b) VALUES (0, '0'), (1, '1');
INSERT INTO tab_nonkey_noco (a) VALUES (0), (1), (2), (3);
INSERT INTO tab_range_range (a, b) VALUES (0, 0), (0, 1), (1, 0), (1, 1);
INSERT INTO tab_range_colo (a) VALUES (0), (1), (2), (3);

SELECT * FROM tab_range;
SELECT * FROM tab_range WHERE a = 2;
SELECT * FROM tab_range WHERE n = '0'; -- fail
SELECT * FROM tab_range_nonkey;
SELECT * FROM tab_nonkey_noco ORDER BY a ASC;
SELECT * FROM tab_range_range;
SELECT * FROM tab_range_colo;

BEGIN;
INSERT INTO tab_range_colo VALUES (4);
SELECT * FROM tab_range_colo;
ROLLBACK;
BEGIN;
INSERT INTO tab_range_colo VALUES (5);
COMMIT;
SELECT * FROM tab_range_colo;

INSERT INTO tab_range_colo VALUES (6), (6);

-- CREATE INDEX

-- table with index
CREATE TABLE tab_range_nonkey2 (a INT, b INT, PRIMARY KEY (a ASC));
CREATE INDEX idx_range ON tab_range_nonkey2 (a);
\d tab_range_nonkey2
INSERT INTO tab_range_nonkey2 (a, b) VALUES (0, 0), (1, 1), (2, 2), (3, 3), (4, 4), (5, 5);
EXPLAIN (COSTS OFF) SELECT * FROM tab_range_nonkey2 WHERE a = 1;
SELECT * FROM tab_range_nonkey2 WHERE a = 1;
/*+IndexScan(tab_range_nonkey2 idx_range)*/EXPLAIN (COSTS OFF) SELECT * FROM tab_range_nonkey2 WHERE a <= 3;
/*+IndexScan(tab_range_nonkey2 idx_range)*/SELECT * FROM tab_range_nonkey2 WHERE a <= 3;
UPDATE tab_range_nonkey2 SET b = b + 1 WHERE a > 3;
SELECT * FROM tab_range_nonkey2;
DELETE FROM tab_range_nonkey2 WHERE a > 3;
SELECT * FROM tab_range_nonkey2;

-- colocated table with non-colocated index
CREATE TABLE tab_range_nonkey3 (a INT, b INT, PRIMARY KEY (a ASC));
CREATE INDEX idx_range_colo ON tab_range_nonkey3 (a) WITH (colocation = true);

-- colocated table with colocated index
CREATE TABLE tab_range_nonkey4 (a INT, b INT, PRIMARY KEY (a ASC));
CREATE INDEX idx_range_noco ON tab_range_nonkey4 (a) WITH (colocation = false);

-- non-colocated table with index
CREATE TABLE tab_range_nonkey_noco (a INT, b INT, PRIMARY KEY (a ASC)) WITH (colocation = false);
CREATE INDEX idx_range2 ON tab_range_nonkey_noco (a);
INSERT INTO tab_range_nonkey_noco (a, b) VALUES (0, 0), (1, 1), (2, 2), (3, 3), (4, 4), (5, 5);
EXPLAIN (COSTS OFF) SELECT * FROM tab_range_nonkey_noco WHERE a = 1;
SELECT * FROM tab_range_nonkey_noco WHERE a = 1;
EXPLAIN (COSTS OFF) SELECT * FROM tab_range_nonkey_noco WHERE a <= 3;
SELECT * FROM tab_range_nonkey_noco WHERE a <= 3;
UPDATE tab_range_nonkey_noco SET b = b + 1 WHERE a > 3;
SELECT * FROM tab_range_nonkey_noco;
DELETE FROM tab_range_nonkey_noco WHERE a > 3;
SELECT * FROM tab_range_nonkey_noco;

create table p_out(a int);
insert into p_out values (1), (2), (3), (4);
create index on p_out(a asc);

create table p_in(a int, primary key(a asc));
insert into p_in values (4);
/*+Set(yb_prefer_bnl false) IndexScan(p_out) NestLoop(p_out p_in) Leading((p_out p_in))*/ explain (analyze, costs off, summary off, timing off, dist) select * from p_out, p_in where p_out.a = p_in.a limit 1;
drop table p_out;
drop table p_in;

-- more tables and indexes
CREATE TABLE tab_range_nonkey_noco2 (a INT, b INT, PRIMARY KEY (a ASC)) WITH (colocation = false);
CREATE INDEX idx_range3 ON tab_range_nonkey_noco2 (a);
INSERT INTO tab_range_nonkey_noco2 (a, b) VALUES (0, 0);
CREATE TABLE tab_range_nonkey_noco3 (a INT, b INT, PRIMARY KEY (a ASC)) WITH (colocation = false);
CREATE INDEX idx_range4 ON tab_range_nonkey_noco3 (a);
CREATE TABLE tab_range_nonkey5 (a INT, b INT, PRIMARY KEY (a ASC));
CREATE INDEX idx_range5 ON tab_range_nonkey5 (a);
CREATE TABLE tbl (r1 INT, r2 INT, v1 INT, v2 INT,
PRIMARY KEY (r1, r2));
CREATE INDEX idx_hash1 on tbl (r1 HASH);
CREATE INDEX idx_hash2 on tbl ((r1, r2) HASH);
CREATE INDEX idx_hash3 on tbl (r1 HASH, r2 ASC);
CREATE UNIQUE INDEX unique_idx_hash1 on tbl (r1 HASH);
CREATE UNIQUE INDEX unique_idx_hash2 on tbl ((r1, r2) HASH);
CREATE UNIQUE INDEX unique_idx_hash3 on tbl (r1 HASH, r2 ASC);
\d tbl
-- Make sure nothing bad happens to UNIQUE constraints after disabling HASH columns
-- for colocated indexes
CREATE TABLE tbl2 (r1 int PRIMARY KEY, r2 int, v1 int, v2 int, UNIQUE(v1));
ALTER TABLE tbl2 ADD CONSTRAINT unique_v2_tbl2 UNIQUE(v2);
\d tbl2

DROP TABLE tbl, tbl2;

-- colocated table with unique index
CREATE TABLE tab_nonkey2 (a INT) WITH (colocation = true);
CREATE UNIQUE INDEX idx_range6 ON tab_nonkey2 (a);

\dt
\di

-- TRUNCATE TABLE

-- truncate colocated table with default index
TRUNCATE TABLE tab_range;
SELECT * FROM tab_range;
INSERT INTO tab_range VALUES (4);
SELECT * FROM tab_range;
INSERT INTO tab_range VALUES (1);
INSERT INTO tab_range VALUES (2), (5);
SELECT * FROM tab_range;
DELETE FROM tab_range WHERE a = 2;
TRUNCATE TABLE tab_range;
SELECT * FROM tab_range;
INSERT INTO tab_range VALUES (2);
SELECT * FROM tab_range;

TRUNCATE TABLE tab_range;

-- truncate non-colocated table without index
TRUNCATE TABLE tab_nonkey_noco;
SELECT * FROM tab_nonkey_noco;

-- truncate colocated table with explicit index
TRUNCATE TABLE tab_range_nonkey2;
SELECT * FROM tab_range_nonkey2;

-- truncate non-colocated table with explicit index
TRUNCATE TABLE tab_range_nonkey_noco2;
SELECT * FROM tab_range_nonkey_noco2;

-- insert and truncate colocated table with explicit index
INSERT INTO tab_nonkey2 VALUES (1), (2), (3);
EXPLAIN (COSTS OFF) SELECT a FROM tab_nonkey2 ORDER BY a;
SELECT a FROM tab_nonkey2 ORDER BY a;
TRUNCATE TABLE tab_nonkey2;
SELECT a FROM tab_nonkey2 ORDER BY a;
INSERT INTO tab_nonkey2 VALUES (2), (4);
SELECT a FROM tab_nonkey2 ORDER BY a;

\dt
\di

-- ALTER TABLE
INSERT INTO tab_range (a) VALUES (0), (1), (2);
INSERT INTO tab_range_nonkey2 (a, b) VALUES (0, 0), (1, 1);

SELECT * FROM tab_range;
SELECT * FROM tab_range_nonkey2;

-- Alter colocated tables
ALTER TABLE tab_range ADD COLUMN x INT;
ALTER TABLE tab_range_nonkey2 DROP COLUMN b;

SELECT * FROM tab_range;
SELECT * FROM tab_range_nonkey2;

ALTER TABLE tab_range_nonkey2 RENAME TO tab_range_nonkey2_renamed;
SELECT * FROM tab_range_nonkey2_renamed;
SELECT * FROM tab_range_nonkey2;

-- Alter colocated table ADD PRIMARY KEY
CREATE TABLE tbl_no_pk (k INT, v INT) WITH (colocation = true);
\d tbl_no_pk
INSERT INTO tbl_no_pk (k, v) VALUES (1, 1), (2, 2), (3, 3);
ALTER TABLE tbl_no_pk ADD PRIMARY KEY (k ASC);
\d tbl_no_pk
SELECT * FROM tbl_no_pk ORDER BY k;

-- Alter colocated table "DROP PRIMARY KEY"
ALTER TABLE tbl_no_pk DROP CONSTRAINT tbl_no_pk_pkey;
\d tbl_no_pk
SELECT * FROM tbl_no_pk ORDER BY k;
DROP TABLE tbl_no_pk;

-- DROP TABLE

-- drop colocated table with default index
DROP TABLE tab_range;
SELECT * FROM tab_range;

-- drop non-colocated table without index
DROP TABLE tab_nonkey_noco;
SELECT * FROM tab_nonkey_noco;

--- drop colocated table with explicit index
DROP TABLE tab_range_nonkey2_renamed;
SELECT * FROM tab_range_nonkey2_renamed;

-- drop non-colocated table with explicit index
DROP TABLE tab_range_nonkey_noco2;
SELECT * FROM tab_range_nonkey_noco2;

-- DROP INDEX

-- drop index on non-colocated table
DROP INDEX idx_range2;
EXPLAIN (COSTS OFF) SELECT * FROM tab_range_nonkey_noco WHERE a = 1;

-- drop index on colocated table
DROP INDEX idx_range5;
EXPLAIN (COSTS OFF) SELECT * FROM tab_range_nonkey5 WHERE a = 1;

\dt
\di

-- Test colocated tables/indexes with SPLIT INTO/SPLIT AT
CREATE TABLE invalid_tbl_split_into (k INT) SPLIT INTO 10 TABLETS;
CREATE TABLE invalid_tbl_split_at (k INT) SPLIT AT VALUES ((100));
CREATE TABLE test_tbl (k INT);
CREATE INDEX invalid_idx_split_into ON test_tbl (k) SPLIT INTO 10 TABLETS;
CREATE INDEX invalid_idx_split_at ON test_tbl (k) SPLIT AT VALUES ((100));
DROP TABLE test_tbl;

-- Test colocated partitioned table and partition tables
CREATE TABLE partitioned_table (
    k1 INT,
    v1 INT,
    v2 TEXT
)
PARTITION BY HASH (k1)
WITH (colocation_id='123456');
SELECT * FROM yb_table_properties('partitioned_table'::regclass::oid);

CREATE TABLE table_partition PARTITION OF partitioned_table
FOR VALUES WITH (modulus 2, remainder 0)
WITH (colocation_id='234567');
SELECT * FROM yb_table_properties('table_partition'::regclass::oid);

-- (new) Colocation test: Parent and child partitions are non-colocated
CREATE TABLE partitioned_table_2 (
    k1 INT,
    v1 INT,
    v2 TEXT,
    PRIMARY KEY (k1 HASH)
)
PARTITION BY HASH (k1)
WITH (colocation=false);

CREATE TABLE partitioned_table_2_0 PARTITION OF partitioned_table_2
FOR VALUES WITH (modulus 2, remainder 0) WITH (colocation=false);

CREATE TABLE partitioned_table_2_1 PARTITION OF partitioned_table_2
FOR VALUES WITH (modulus 2, remainder 1)  WITH (colocation=false);

INSERT INTO partitioned_table_2 (SELECT * FROM generate_series(1,10));

SELECT num_tablets, num_hash_key_columns, is_colocated FROM yb_table_properties('partitioned_table_2'::regclass::oid);
SELECT num_tablets, num_hash_key_columns, is_colocated FROM yb_table_properties('partitioned_table_2_0'::regclass::oid);
SELECT num_tablets, num_hash_key_columns, is_colocated FROM yb_table_properties('partitioned_table_2_1'::regclass::oid);
SELECT relname, reloptions FROM pg_class WHERE relname LIKE '%partitioned_table_2%' ORDER BY relname;

-- (new) Colocation test: Parent partitioned table is colocated
-- child partitions can be colocated or non-colocated
CREATE TABLE partitioned_table_3 (
    k1 INT,
    v1 INT,
    v2 TEXT
)
PARTITION BY RANGE (k1);

-- non-colocated hash partitioned child partition
CREATE TABLE partitioned_table_3_0 PARTITION OF partitioned_table_3(k1, v1, v2, PRIMARY KEY(k1 HASH))
FOR VALUES FROM (0) TO (10) WITH (colocation=false);

-- colocated child partition using default db settings
CREATE TABLE partitioned_table_3_1 PARTITION OF partitioned_table_3
FOR VALUES FROM (11) TO (20);

-- colocated range partitioned child partition
CREATE TABLE partitioned_table_3_def PARTITION OF partitioned_table_3(k1, v1, v2, PRIMARY KEY(k1 ASC))
DEFAULT WITH (colocation=true);

INSERT INTO partitioned_table_3 (SELECT * FROM generate_series(1,10));

SELECT num_tablets, num_hash_key_columns, is_colocated FROM yb_table_properties('partitioned_table_3'::regclass::oid);
SELECT num_tablets, num_hash_key_columns, is_colocated FROM yb_table_properties('partitioned_table_3_0'::regclass::oid);
SELECT num_tablets, num_hash_key_columns, is_colocated FROM yb_table_properties('partitioned_table_3_1'::regclass::oid);
SELECT num_tablets, num_hash_key_columns, is_colocated FROM yb_table_properties('partitioned_table_3_def'::regclass::oid);
SELECT relname, reloptions FROM pg_class WHERE relname LIKE '%partitioned_table_3%' ORDER BY relname;

-- drop database
\c yugabyte
DROP DATABASE colocation_test;

-- Test syntax change as a result of Colocation GA change
-- Fail: only one of 'colocation' and 'colocated' options can be specified in CREATE DATABASE
CREATE DATABASE colocation_test colocated = true colocation = true;
-- Succeed with deprecated warning: create a colocated database using old syntax
CREATE DATABASE colocation_test colocated = true;
DROP DATABASE colocation_test;
-- Succeed: create a colocated database using new syntax
CREATE DATABASE colocation_test colocation = true;
\c colocation_test

-- Fail: only one of 'colocation' and 'colocated' options can be specified in CREATE TABLE
CREATE TABLE tbl_colocated_colocation (k INT, v INT)
WITH (colocation = true, colocated = true);
-- Succeed with deprecated warning: create a colocated table using old syntax
CREATE TABLE tbl_colocated (k INT, v INT) WITH (colocated = true);
-- Succeed: create a colocated table using new syntax
CREATE TABLE tbl_colocation (k INT, v INT) WITH (colocation = true);
-- Check colocated table footer
\d tbl_colocation
-- Create and describe a table opt out of colocation
CREATE TABLE tbl_no_colocation (k INT, v INT) WITH (colocation = false);
\d tbl_no_colocation

-- Drop database
\c yugabyte
DROP DATABASE colocation_test;

-- Test Colocation GA special characteristics different from legacy colocated database
CREATE DATABASE colocation_test colocation = true;
\c colocation_test

-- Lazily create the default implicit tablegroup
SELECT * FROM pg_yb_tablegroup;
CREATE TABLE tbl (k INT, v INT);
SELECT * FROM pg_yb_tablegroup;

-- Check for dependency between colocated table and default tablegroup
SELECT * FROM pg_depend, pg_yb_tablegroup WHERE classid = 'pg_class'::regclass
AND objid = 'tbl'::regclass AND refclassid = 'pg_yb_tablegroup'::regclass
AND refobjid = pg_yb_tablegroup.oid AND grpname = 'default';
DROP TABLEGROUP "default";

-- The default tablegroup cannot be dropped
DROP TABLEGROUP "default" CASCADE;
DROP TABLE tbl;
DROP TABLEGROUP "default";

-- Cannot set privileges of an implicit tablegroup
CREATE ROLE test_role;
GRANT CREATE ON TABLEGROUP "default" TO test_role;
REVOKE CREATE ON TABLEGROUP "default" FROM test_role;

-- Cannot rename an implicit tablegroup
ALTER TABLEGROUP "default" RENAME TO renamed;

-- Any user can create tables/indexes in an implicit tablegroup
GRANT CREATE ON SCHEMA public TO test_role;
SET SESSION AUTHORIZATION test_role;
CREATE TABLE test_role_table (k INT PRIMARY KEY, v TEXT);
SELECT * FROM pg_tables WHERE tablename = 'test_role_table';
CREATE UNIQUE INDEX unique_idx ON test_role_table(v);
SELECT rolname FROM pg_roles JOIN pg_class
ON pg_roles.oid = pg_class.relowner WHERE pg_class.relname = 'unique_idx';
RESET SESSION AUTHORIZATION;

-- The default tablegroup cannot be used explicitly
CREATE TABLE invalid_tbl (k int) TABLEGROUP "default";

-- Test distinct pushdown for colocated table
CREATE TABLE tbl_colo(r1 INT, r2 INT, r3 INT, r4 INT, r5 INT) WITH (colocation = TRUE);
CREATE INDEX ON tbl_colo(r1 asc, r3 asc, r5 asc);
INSERT INTO tbl_colo (SELECT 1, i, i, i, i FROM generate_series(1, 100) AS i);
INSERT INTO tbl_colo (SELECT 2, i, i, i, i FROM generate_series(1, 100) AS i);
INSERT INTO tbl_colo (SELECT 3, i, i, i, i FROM generate_series(1, 100) AS i);
EXPLAIN (COSTS OFF) SELECT DISTINCT r1 FROM tbl_colo WHERE r3 <= 1;
SELECT DISTINCT r1 FROM tbl_colo WHERE r3 <= 1;
/*+Set(enable_hashagg false)*/ EXPLAIN (COSTS OFF) SELECT DISTINCT r1 FROM tbl_colo WHERE r3 <= 1;
/*+Set(enable_hashagg false)*/ SELECT DISTINCT r1 FROM tbl_colo WHERE r3 <= 1;

-- Drop database
\c yugabyte
DROP DATABASE colocation_test;

-- Test Colocated Materialized View describe
CREATE DATABASE colocation_test WITH colocation = true;
\c colocation_test
CREATE TABLE t1 (a INT PRIMARY KEY);
CREATE MATERIALIZED VIEW m1 AS SELECT * FROM t1;
CREATE MATERIALIZED VIEW m2 with (colocation = true) AS SELECT * FROM t1;
CREATE MATERIALIZED VIEW m3 with (colocation = false) AS SELECT * FROM t1;

\d m1
\d m2
\d m3

\c yugabyte
DROP DATABASE colocation_test;

-- Test Colocated Materialized View
CREATE DATABASE colocation_test WITH colocation = true;
\c colocation_test
CREATE TABLE t1 (a INT PRIMARY KEY) WITH (colocation = true);
CREATE TABLE t2 (b INT PRIMARY KEY) WITH (colocation = false);
CREATE MATERIALIZED VIEW m0 WITH (colocation = true) as SELECT * FROM t1;
CREATE MATERIALIZED VIEW m1 WITH (colocation = false) as SELECT * FROM t1;
CREATE MATERIALIZED VIEW m2 WITH (colocation = true) as SELECT * FROM t2;
CREATE MATERIALIZED VIEW m3 WITH (colocation = false) as SELECT * FROM t2;
CREATE MATERIALIZED VIEW m4 WITH (colocation = true) as SELECT * FROM t1, t2;
CREATE MATERIALIZED VIEW m5 WITH (colocation = false) as SELECT * FROM t1, t2;
select is_colocated from yb_table_properties('m0'::regclass);
select is_colocated from yb_table_properties('m1'::regclass);
select is_colocated from yb_table_properties('m2'::regclass);
select is_colocated from yb_table_properties('m3'::regclass);
select is_colocated from yb_table_properties('m4'::regclass);
select is_colocated from yb_table_properties('m5'::regclass);

-- Test yb_use_hash_splitting_by_default=false (Postgres compatibility)
CREATE OR REPLACE FUNCTION get_table_indexes(table_name text)
    RETURNS TABLE(
                     relname name,
                     indisprimary boolean,
                     indisunique boolean,
                     indexdef text,
                     constraintdef text
                 ) AS $$
BEGIN
    RETURN QUERY EXECUTE
        'SELECT c2.relname, i.indisprimary, i.indisunique, pg_catalog.pg_get_indexdef(i.indexrelid, 0, true), ' ||
        'pg_catalog.pg_get_constraintdef(con.oid, true) ' ||
        'FROM pg_catalog.pg_class c, pg_catalog.pg_class c2, pg_catalog.pg_index i ' ||
        'LEFT JOIN pg_catalog.pg_constraint con ON (conrelid = i.indrelid AND conindid = i.indexrelid AND contype IN (''p'',''u'',''x'')) ' ||
        'WHERE c.oid = ' || quote_literal(table_name) || '::regclass AND c.oid = i.indrelid AND i.indexrelid = c2.oid ' ||
        'ORDER BY i.indisprimary DESC, i.indisunique DESC, c2.relname';
END;
$$ LANGUAGE plpgsql;

-- With HASH as default, creating a colocated table or index with SPLIT AT should fail
CREATE INDEX ON t1 (b) SPLIT AT VALUES((10), (20), (30));
CREATE TABLE split_fail(a int primary key, b int) SPLIT AT VALUES ((1000),(2000),(3000));

SET yb_use_hash_splitting_by_default = false;
CREATE TABLE foo(a int primary key, b int, c int);
SELECT * FROM get_table_indexes('foo');

CREATE TABLE bar(a int, b int, c int, primary key(a, b));
SELECT * FROM get_table_indexes('bar');

CREATE TABLE baz(a int, b int, c int, primary key((a,b) HASH, c));


CREATE TABLE qux(a int, b int, c int);

ALTER TABLE qux ADD PRIMARY KEY(a);
SELECT * FROM get_table_indexes('qux');
ALTER TABLE qux DROP CONSTRAINT qux_pkey;

ALTER TABLE qux ADD PRIMARY KEY(a,b);
SELECT * FROM get_table_indexes('qux');
ALTER TABLE qux DROP CONSTRAINT qux_pkey;

ALTER TABLE qux ADD PRIMARY KEY(a,b ASC);
SELECT * FROM get_table_indexes('qux');
ALTER TABLE qux DROP CONSTRAINT qux_pkey;

ALTER TABLE qux ADD PRIMARY KEY(a,b HASH);

CREATE INDEX ON qux (b);
CREATE INDEX ON qux (b HASH);
CREATE INDEX ON qux (c ASC);
CREATE INDEX ON qux ((a, c), b);
CREATE INDEX ON qux ((a, c));
CREATE INDEX ON qux (a, b);
CREATE INDEX ON qux (b, c ASC);
CREATE INDEX ON qux (b, c HASH);

SELECT * FROM get_table_indexes('qux');

-- With ASC as default, creating a colocated table or index with SPLIT AT should fail
CREATE INDEX ON qux (b) SPLIT AT VALUES((10), (20), (30));
CREATE TABLE split_table(a int primary key, b int) SPLIT AT VALUES ((1000),(2000),(3000));

-- Test Table Rewrite operations with table colocation option
CREATE TABLE non_col_tbl_without_pk (k INT) WITH (colocation=0);
INSERT INTO non_col_tbl_without_pk SELECT generate_series(1, 100);
ALTER TABLE non_col_tbl_without_pk ADD PRIMARY KEY(k);
\d non_col_tbl_without_pk
SELECT min(k), max(k) FROM non_col_tbl_without_pk;

CREATE TABLE col_tbl_without_pk (k INT) WITH (colocation=1);
INSERT INTO col_tbl_without_pk SELECT generate_series(1, 10);
ALTER TABLE col_tbl_without_pk ADD PRIMARY KEY(k);
\d col_tbl_without_pk
SELECT sum(k) FROM col_tbl_without_pk;

CREATE MATERIALIZED VIEW non_col_mv WITH (colocation=0) AS SELECT * FROM col_tbl_without_pk WHERE k % 2 = 0;
CREATE MATERIALIZED VIEW col_mv WITH (colocation=1) AS SELECT * FROM col_tbl_without_pk WHERE k % 2 = 1;
SELECT sum(k) FROM non_col_mv;
SELECT sum(k) FROM col_mv;
INSERT INTO col_tbl_without_pk VALUES (11);
REFRESH MATERIALIZED VIEW non_col_mv;
REFRESH MATERIALIZED VIEW col_mv;
SELECT sum(k) FROM non_col_mv;
SELECT sum(k) FROM col_mv;

-- Test table partitions with colocation option
CREATE TABLE partitioned_table (k INT) PARTITION BY LIST (k);
CREATE TABLE col_table_partition PARTITION OF partitioned_table FOR VALUES IN (2) WITH (COLOCATION=TRUE);
\d col_table_partition
CREATE TABLE non_col_table_partition PARTITION OF partitioned_table FOR VALUES IN (4) WITH (COLOCATION=FALSE);
\d non_col_table_partition

INSERT INTO partitioned_table VALUES (2), (4);
SELECT * FROM col_table_partition;
SELECT * FROM non_col_table_partition;

-- Test NULLS [NOT] DISTINCT WITH
CREATE TABLE tbl3 (k int, v int);
CREATE UNIQUE INDEX tbl3_k_u ON tbl3(k) NULLS NOT DISTINCT WITH (colocation_id=2929292929);
CREATE INDEX tbl3_v_rtoid ON tbl3(v) NULLS DISTINCT WITH (row_type_oid = 1111111, colocation_id=2828282828);

set yb_enable_create_with_table_oid = on;
CREATE UNIQUE INDEX tbl3_v_u_toid ON tbl3(v) NULLS NOT DISTINCT WITH (table_oid = 2222222, colocation_id=2727272727);
CREATE INDEX tbl3_k_many_oids ON tbl3(k) NULLS NOT DISTINCT WITH (colocation_id=2626262626, row_type_oid = 3333333, table_oid = 4444444);
set yb_enable_create_with_table_oid = off;

\d tbl3
SELECT * FROM get_table_indexes('tbl3');

-- Test include_yb_metadata = true
SET yb_format_funcs_include_yb_metadata = on;
\d tbl3
SELECT * FROM get_table_indexes('tbl3');
SET yb_format_funcs_include_yb_metadata = off;

\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/parameterized_query.sql'
\i :filename
\set R1 true
\set R2 false
\set query 'CREATE TABLE row_cmp_colo_:R (a int, b int, PRIMARY KEY (a ASC, b ASC)) WITH (colocation = :R);'
\i :run_query
\set query 'INSERT INTO row_cmp_colo_:R VALUES (1, 1), (1, 9), (2, 5), (3, 2), (3, 8);'
\i :run_query
\set Q1 '> (1, 9)'
\set Q2 '>= (2, 5)'
\set Q3 '< (2, 5)'
\set Q4 '<= (1, 9)'
\set query 'SELECT a, b FROM row_cmp_colo_:R WHERE (a, b) :Q ORDER BY a, b;'
\i :run_query
-- A row bound on top of equality on every key column.  PgGate looks such rows
-- up by ybctid and drops each ybctid that falls outside the row bound (#40821).
EXPLAIN (COSTS OFF) SELECT a, b FROM row_cmp_colo_true
    WHERE a = 1 AND b = 1 AND (a, b) <= (2, 2);
\set Q1 'a = 1 AND b = 1 AND (a, b) <= (2, 2)'
\set Q2 'a = 1 AND b = 1 AND (a, b) < (2, 2)'
\set Q3 'a = 1 AND b = 1 AND (a, b) <= (1, 1)'
\set Q4 'a = 1 AND b IN (1, 9) AND (a, b) <= (2, 2)'
\set Q5 'a = 1 AND b = 1 AND (a, b) >= (0, 0) AND (a, b) <= (2, 2)'
\set query 'SELECT a, b FROM row_cmp_colo_:R WHERE :Q ORDER BY a, b;'
\i :run_query
\set Q1 'a = 1 AND b = 1 AND (a, b) < (1, 1)'
\set Q2 'a = 1 AND b = 1 AND (a, b) >= (1, 1)'
\set Q3 'a = 1 AND b = 1 AND (a, b) > (1, 1)'
\set Q4 'a = 1 AND b = 1 AND (a, b) > (5, 5)'
\unset Q5
\i :run_query
SET plan_cache_mode = force_generic_plan;
\set query 'PREPARE row_cmp_:R (int, int, int, int) AS SELECT a, b FROM row_cmp_colo_:R WHERE a = $1 AND b = $2 AND (a, b) <= ($3, $4);'
\i :run_query
\set query 'EXECUTE row_cmp_:R (1, 1, 2, 2);'
\i :run_query
RESET plan_cache_mode;
-- With a DESC first key column, (a, b) >= (0, 0) bounds the scan from above in
-- DocDB key order, so it hits the same ybctid filter as an upper bound (#40821).
\set query 'CREATE TABLE row_cmp_desc_:R (a int, b int, PRIMARY KEY (a DESC, b ASC)) WITH (colocation = :R);'
\i :run_query
\set query 'INSERT INTO row_cmp_desc_:R VALUES (1, 1), (1, 9), (2, 5);'
\i :run_query
EXPLAIN (COSTS OFF) SELECT a, b FROM row_cmp_desc_true
    WHERE a = 1 AND b = 1 AND (a, b) >= (0, 0);
\set Q1 'a = 1 AND b = 1 AND (a, b) >= (0, 0)'
\set Q2 'a = 1 AND b = 1 AND (a, b) <= (2, 2)'
\unset Q3
\unset Q4
\set query 'SELECT a, b FROM row_cmp_desc_:R WHERE :Q ORDER BY a, b;'
\i :run_query
-- UPDATE and DELETE find their rows through the same ybctid lookup.  Before the
-- fix they changed no rows (#40821).
\set query 'CREATE TABLE row_cmp_dml_:R (a int, b int, v int, PRIMARY KEY (a ASC, b ASC)) WITH (colocation = :R);'
\i :run_query
\set query 'INSERT INTO row_cmp_dml_:R VALUES (1, 1, 0), (1, 2, 0);'
\i :run_query
\set query 'UPDATE row_cmp_dml_:R SET v = 1 WHERE a = 1 AND b = 1 AND (a, b) <= (2, 2);'
\i :run_query
\set query 'DELETE FROM row_cmp_dml_:R WHERE a = 1 AND b = 2 AND (a, b) <= (2, 2);'
\i :run_query
\set query 'SELECT * FROM row_cmp_dml_:R ORDER BY a, b;'
\i :run_query

\c yugabyte
DROP DATABASE colocation_test;
