-- Test to ensure that all FETCHes on a cursor see the transaction's writes as of the cursor's
-- snapshot, which is taken by DECLARE: data written by the same transaction after DECLARE isn't
-- visible to any FETCH.
--
-- NOTE: a low ysql_prefetch_limit is needed to ensure the test is reliable i.e., it should fail if
-- a later FETCH sees writes made after DECLARE. If the ysql_prefetch_limit is higher than the table
-- size, the first FETCH would read every row, and the later FETCHes would return the prefetched
-- rows without reading again.

CREATE TABLE t1(k INT, PRIMARY KEY(k ASC)) SPLIT AT VALUES((2));
INSERT INTO t1 SELECT i FROM generate_series(1, 2) AS i;
BEGIN;
DECLARE c1 SCROLL CURSOR FOR SELECT * FROM t1;
INSERT INTO t1 VALUES(3); -- rows inserted after DECLARE are not visible to the cursor
INSERT INTO t1 VALUES(4);
FETCH 1 FROM c1;
INSERT INTO t1 VALUES(5); -- rows inserted after the first FETCH should not be visible
INSERT INTO t1 VALUES(6);
SELECT count(*) FROM t1; -- this statement uses a new in_txn_limit and hence sees all rows
FETCH 10 FROM c1;
ROLLBACK;