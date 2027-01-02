--
-- Primary key tracking when relations are built by the catalog preload path
--
-- A column under a primary key cannot lose its NOT NULL, with or without
-- yb_test_preload_catalog_tables.

-- Deferrable primary key
CREATE TEMP TABLE tdef (a int PRIMARY KEY DEFERRABLE, b int);
ALTER TABLE tdef ALTER COLUMN a DROP NOT NULL;
SET yb_test_preload_catalog_tables = on;
ALTER TABLE tdef ALTER COLUMN a DROP NOT NULL;
RESET yb_test_preload_catalog_tables;
INSERT INTO tdef VALUES (NULL, 1);

-- Invalid primary key on a partitioned table
CREATE TABLE pp (a int NOT NULL) PARTITION BY RANGE (a);
CREATE TABLE pp1 PARTITION OF pp FOR VALUES FROM (0) TO (10);
ALTER TABLE ONLY pp ADD PRIMARY KEY (a);
SELECT indisvalid FROM pg_index WHERE indrelid = 'pp'::regclass;
ALTER TABLE pp ALTER COLUMN a DROP NOT NULL;
SET yb_test_preload_catalog_tables = on;
ALTER TABLE pp ALTER COLUMN a DROP NOT NULL;
RESET yb_test_preload_catalog_tables;

DROP TABLE pp;
