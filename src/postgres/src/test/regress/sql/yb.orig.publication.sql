--
-- PUBLICATION
--
CREATE ROLE regress_publication_user LOGIN SUPERUSER;
SET SESSION AUTHORIZATION 'regress_publication_user';

CREATE TABLE testpub_tbl1 (id serial primary key, data text);
CREATE TABLE testpub_tbl2 (id int primary key, data text);
CREATE TABLE testpub_tbl3_nopk (foo int, bar int);
CREATE TABLE testpub_tbl4_nopk (foo int, bar int);

CREATE PUBLICATION testpub FOR ALL TABLES;

-- All tables (including those without primary key) are included.
SELECT * FROM pg_publication_tables;

-- Tables without primary key are allowed in an explicit list publication.
CREATE PUBLICATION testpub_explicit_list FOR TABLE testpub_tbl2, testpub_tbl3_nopk;

DROP PUBLICATION testpub;
DROP TABLE testpub_tbl1;
DROP TABLE testpub_tbl2;
DROP TABLE testpub_tbl3_nopk;
DROP TABLE testpub_tbl4_nopk;

RESET SESSION AUTHORIZATION;
DROP ROLE regress_publication_user;

-- Test yb_db_admin role can create publications with ALL TABLES
CREATE SCHEMA my_schema;
CREATE ROLE regress_yb_db_admin_user LOGIN;
SET SESSION AUTHORIZATION 'regress_yb_db_admin_user';
--should fail
CREATE PUBLICATION testpub_all_tables FOR ALL TABLES;
RESET SESSION AUTHORIZATION;
GRANT CREATE ON DATABASE yugabyte TO regress_yb_db_admin_user;
GRANT yb_db_admin TO regress_yb_db_admin_user WITH ADMIN OPTION;
SET SESSION AUTHORIZATION 'regress_yb_db_admin_user';
--should succeed
CREATE PUBLICATION testpub_all_tables FOR ALL TABLES;
RESET SESSION AUTHORIZATION;
DROP PUBLICATION testpub_all_tables;
RESET SESSION AUTHORIZATION;

CREATE ROLE regress_publication_superuser1 LOGIN SUPERUSER;
CREATE ROLE regress_yb_db_user1 LOGIN;
CREATE ROLE regress_yb_db_user2 LOGIN;
SET SESSION AUTHORIZATION 'regress_publication_superuser1';
CREATE PUBLICATION pub_all_tables1 FOR ALL TABLES;
--should succeed
ALTER PUBLICATION pub_all_tables1 OWNER TO regress_yb_db_user1;
SET SESSION AUTHORIZATION 'regress_yb_db_user1';
--should fail
ALTER PUBLICATION pub_all_tables1 OWNER TO regress_yb_db_user2;
RESET SESSION AUTHORIZATION;
CREATE PUBLICATION pub_all_tables2 FOR ALL TABLES;
CREATE ROLE regress_yb_db_admin_user2 LOGIN;
GRANT CREATE ON DATABASE yugabyte TO regress_yb_db_admin_user2;
GRANT yb_db_admin TO regress_yb_db_admin_user2 WITH ADMIN OPTION;
SET SESSION AUTHORIZATION 'regress_yb_db_admin_user';
--should succeed
ALTER PUBLICATION pub_all_tables2 OWNER TO regress_yb_db_admin_user2;
ALTER PUBLICATION pub_all_tables2 OWNER TO regress_yb_db_user1;
RESET SESSION AUTHORIZATION;

-- #22490: row filter with REPLICA IDENTITY DEFAULT should allow UPDATE/DELETE
-- when the filter only references replica identity (PK) columns.
CREATE TABLE yb_pub_rf_t(a int, b int, c text, PRIMARY KEY(a,c));
ALTER TABLE yb_pub_rf_t REPLICA IDENTITY DEFAULT;
SET client_min_messages = 'ERROR';
CREATE PUBLICATION yb_pub_rf FOR TABLE yb_pub_rf_t WHERE (a > 5 AND c = 'NSW');
RESET client_min_messages;

INSERT INTO yb_pub_rf_t VALUES (6, 106, 'NSW');
UPDATE yb_pub_rf_t SET b = 999 WHERE a = 6 AND c = 'NSW';
DELETE FROM yb_pub_rf_t WHERE a = 6 AND c = 'NSW';

DROP PUBLICATION yb_pub_rf;
DROP TABLE yb_pub_rf_t;

-- #22555: row filter with REPLICA IDENTITY CHANGE should allow UPDATE/DELETE
-- when the filter only references replica identity (PK) columns.
CREATE TABLE yb_pub_rf_change(a int, b int, c text, PRIMARY KEY(a,c));
ALTER TABLE yb_pub_rf_change REPLICA IDENTITY CHANGE;
SET client_min_messages = 'ERROR';
CREATE PUBLICATION yb_pub_rf_change FOR TABLE yb_pub_rf_change WHERE (a > 5 AND c = 'NSW');
RESET client_min_messages;

INSERT INTO yb_pub_rf_change VALUES (6, 106, 'NSW');
UPDATE yb_pub_rf_change SET b = 999 WHERE a = 6 AND c = 'NSW';
DELETE FROM yb_pub_rf_change WHERE a = 6 AND c = 'NSW';

DROP PUBLICATION yb_pub_rf_change;
DROP TABLE yb_pub_rf_change;

-- Clean up stale FOR ALL TABLES publications from earlier tests so they
-- don't affect the no-publication scenario below.
DROP PUBLICATION IF EXISTS pub_all_tables1;
DROP PUBLICATION IF EXISTS pub_all_tables2;

-- #30885: Test yb_cdcsdk_allow_dml_without_pk flag behavior.
-- Default (flag=false): CHANGE and DEFAULT RI block UPDATE/DELETE on
-- non-PK tables under a publication (PG parity). FULL always allows.
-- Flag=true: CHANGE and DEFAULT RI allow UPDATE/DELETE.

-- Scenario 1: Default blocks CHANGE RI on non-PK table
CREATE TABLE yb_nopk_change(a int, b int, c text, PRIMARY KEY(a,c));
ALTER TABLE yb_nopk_change REPLICA IDENTITY CHANGE;
CREATE PUBLICATION yb_pub_nopk_change FOR TABLE yb_nopk_change;

INSERT INTO yb_nopk_change VALUES (1, 10, 'X');
UPDATE yb_nopk_change SET b = 20 WHERE a = 1 AND c = 'X';
DELETE FROM yb_nopk_change WHERE a = 1 AND c = 'X';

INSERT INTO yb_nopk_change VALUES (1, 10, 'X');
ALTER TABLE yb_nopk_change DROP CONSTRAINT yb_nopk_change_pkey;

INSERT INTO yb_nopk_change VALUES (2, 20, 'Y');
UPDATE yb_nopk_change SET b = 30 WHERE a = 1;
DELETE FROM yb_nopk_change WHERE a = 1;

DROP PUBLICATION yb_pub_nopk_change;
DROP TABLE yb_nopk_change;

-- Scenario 2: Default blocks DEFAULT RI on non-PK table
CREATE TABLE yb_nopk_default(a int, b int, c text, PRIMARY KEY(a,c));
CREATE PUBLICATION yb_pub_nopk_default FOR TABLE yb_nopk_default;

INSERT INTO yb_nopk_default VALUES (1, 10, 'X');
UPDATE yb_nopk_default SET b = 20 WHERE a = 1 AND c = 'X';
DELETE FROM yb_nopk_default WHERE a = 1 AND c = 'X';

INSERT INTO yb_nopk_default VALUES (1, 10, 'X');
ALTER TABLE yb_nopk_default DROP CONSTRAINT yb_nopk_default_pkey;

INSERT INTO yb_nopk_default VALUES (2, 20, 'Y');
UPDATE yb_nopk_default SET b = 30 WHERE a = 1;
DELETE FROM yb_nopk_default WHERE a = 1;

DROP PUBLICATION yb_pub_nopk_default;
DROP TABLE yb_nopk_default;

-- Scenario 3: Flag=true allows CHANGE RI on non-PK table
SET yb_cdcsdk_allow_dml_without_pk = true;

CREATE TABLE yb_nopk_allow_change(a int, b int, c text, PRIMARY KEY(a,c));
ALTER TABLE yb_nopk_allow_change REPLICA IDENTITY CHANGE;
CREATE PUBLICATION yb_pub_allow_change FOR TABLE yb_nopk_allow_change;
ALTER TABLE yb_nopk_allow_change DROP CONSTRAINT yb_nopk_allow_change_pkey;

INSERT INTO yb_nopk_allow_change VALUES (1, 10, 'X');
UPDATE yb_nopk_allow_change SET b = 20 WHERE a = 1;
DELETE FROM yb_nopk_allow_change WHERE a = 1;

DROP PUBLICATION yb_pub_allow_change;
DROP TABLE yb_nopk_allow_change;

-- Scenario 4: Flag=true allows DEFAULT RI on non-PK table
CREATE TABLE yb_nopk_allow_default(a int, b int, c text, PRIMARY KEY(a,c));
CREATE PUBLICATION yb_pub_allow_default FOR TABLE yb_nopk_allow_default;
ALTER TABLE yb_nopk_allow_default DROP CONSTRAINT yb_nopk_allow_default_pkey;

INSERT INTO yb_nopk_allow_default VALUES (1, 10, 'X');
UPDATE yb_nopk_allow_default SET b = 20 WHERE a = 1;
DELETE FROM yb_nopk_allow_default WHERE a = 1;

DROP PUBLICATION yb_pub_allow_default;
DROP TABLE yb_nopk_allow_default;
RESET yb_cdcsdk_allow_dml_without_pk;

-- Scenario 5: FULL RI always allows on non-PK table
CREATE TABLE yb_nopk_full(a int, b int, c text, PRIMARY KEY(a,c));
ALTER TABLE yb_nopk_full REPLICA IDENTITY FULL;
CREATE PUBLICATION yb_pub_nopk_full FOR TABLE yb_nopk_full;
ALTER TABLE yb_nopk_full DROP CONSTRAINT yb_nopk_full_pkey;

INSERT INTO yb_nopk_full VALUES (1, 10, 'X');
UPDATE yb_nopk_full SET b = 20 WHERE a = 1;
DELETE FROM yb_nopk_full WHERE a = 1;

DROP PUBLICATION yb_pub_nopk_full;
DROP TABLE yb_nopk_full;

-- Scenario 6: Without a publication, UPDATE/DELETE should work on a table
-- with CHANGE RI both with and without a primary key.
CREATE TABLE yb_ri_change_no_pub(a int, b int, c text, PRIMARY KEY(a,c));
ALTER TABLE yb_ri_change_no_pub REPLICA IDENTITY CHANGE;
INSERT INTO yb_ri_change_no_pub VALUES (1, 10, 'X');
UPDATE yb_ri_change_no_pub SET b = 20 WHERE a = 1 AND c = 'X';
DELETE FROM yb_ri_change_no_pub WHERE a = 1 AND c = 'X';

INSERT INTO yb_ri_change_no_pub VALUES (1, 10, 'X');
ALTER TABLE yb_ri_change_no_pub DROP CONSTRAINT yb_ri_change_no_pub_pkey;

INSERT INTO yb_ri_change_no_pub VALUES (2, 20, 'Y');
UPDATE yb_ri_change_no_pub SET b = 30 WHERE a = 1;
DELETE FROM yb_ri_change_no_pub WHERE a = 1;
DROP TABLE yb_ri_change_no_pub;

-- FOR ALL TABLES ... EXCEPT leaves the excluded tables out of the
-- publication's table list (#35638).  With publish_via_partition_root, YB's
-- list also holds the partitions (the view hides those whose root is listed),
-- so excluding a partitioned table must drop its partitions too.
CREATE TABLE yb_exc_t1 (a int PRIMARY KEY);
CREATE TABLE yb_exc_t2 (a int PRIMARY KEY);
CREATE TABLE yb_exc_parted (a int PRIMARY KEY) PARTITION BY RANGE (a);
CREATE TABLE yb_exc_parted_1 PARTITION OF yb_exc_parted FOR VALUES FROM (0) TO (10);
SET client_min_messages = 'ERROR';
CREATE PUBLICATION yb_pub_exc FOR ALL TABLES
	EXCEPT (TABLE yb_exc_t2, yb_exc_parted);
CREATE PUBLICATION yb_pub_exc_viaroot FOR ALL TABLES
	EXCEPT (TABLE yb_exc_t2, yb_exc_parted)
	WITH (publish_via_partition_root = true);
CREATE PUBLICATION yb_pub_exc_t2_viaroot FOR ALL TABLES
	EXCEPT (TABLE yb_exc_t2)
	WITH (publish_via_partition_root = true);
RESET client_min_messages;
SELECT pubname, tablename FROM pg_publication_tables
	WHERE pubname LIKE 'yb_pub_exc%' AND tablename LIKE 'yb_exc%'
	ORDER BY pubname, tablename;
DROP PUBLICATION yb_pub_exc;
DROP PUBLICATION yb_pub_exc_viaroot;
DROP PUBLICATION yb_pub_exc_t2_viaroot;
DROP TABLE yb_exc_t1, yb_exc_t2, yb_exc_parted;
