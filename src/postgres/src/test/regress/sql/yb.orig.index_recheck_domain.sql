---
--- YB Index Recheck Test: cases that only a domain can have
---
--- yb.orig.index_recheck runs its cross type cases on a table of plain types
--- and on a twin whose columns are domains over those types.  The cases here
--- have no plain twin.
---
--- Cases:
--- 1. Domains with a constraint.
--- 2. A domain that ships with information_schema.
--- 3. A domain over another domain.

\set explain_analyze 'EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF)'
SET enable_seqscan = off;

--- - ---
--- 1 --- Domains with a constraint (#26726)
--- - ---
CREATE DOMAIN positive_int AS INT CHECK (VALUE > 0);
CREATE DOMAIN non_empty_text AS TEXT CHECK (VALUE <> '');

CREATE TABLE t_domain_int(placeholder int, i positive_int, s serial PRIMARY KEY);
CREATE TABLE t_domain_text(placeholder int, t non_empty_text, s serial PRIMARY KEY);

CREATE INDEX ON t_domain_int(i ASC);
CREATE INDEX ON t_domain_text(t ASC);

INSERT INTO t_domain_int SELECT i, i FROM generate_series(1, 10) i;
INSERT INTO t_domain_text SELECT i, i::text FROM generate_series(1, 10) i;

:explain_analyze SELECT * FROM t_domain_int WHERE i = 1;
:explain_analyze SELECT * FROM t_domain_text WHERE t = '1';

DROP TABLE t_domain_int, t_domain_text;
DROP DOMAIN positive_int, non_empty_text;

--- - ---
--- 2 --- A domain that ships with information_schema
--- - ---
CREATE TABLE t_domain_initdb(k information_schema.cardinal_number, v int, PRIMARY KEY(k ASC));
INSERT INTO t_domain_initdb SELECT i, i FROM generate_series(1, 10) i;
:explain_analyze SELECT * FROM t_domain_initdb WHERE k = 5;
DROP TABLE t_domain_initdb;

--- - ---
--- 3 --- A domain over another domain
--- - ---

-- The key is two domains away from int2 and must behave like an int2 column.
-- 65541 does not fit in int2 and would become 5 if it were narrowed, a key
-- that holds a row, so a wrong answer would be visible.
CREATE DOMAIN dom_small AS int2;
CREATE DOMAIN dom_small_positive AS dom_small CHECK (VALUE > 0);

CREATE TABLE t_domain_nested(k dom_small_positive, v int, PRIMARY KEY(k ASC));
INSERT INTO t_domain_nested SELECT i, i FROM generate_series(1, 10) i;

:explain_analyze SELECT * FROM t_domain_nested WHERE k = 5;
:explain_analyze SELECT * FROM t_domain_nested WHERE k < 3;
:explain_analyze SELECT * FROM t_domain_nested WHERE k IN (1, 2, 65541);
:explain_analyze SELECT * FROM t_domain_nested WHERE k = 65541;
SELECT * FROM t_domain_nested WHERE k IN (1, 2, 65541) ORDER BY k;
SELECT * FROM t_domain_nested WHERE k = 65541;

DROP TABLE t_domain_nested;
DROP DOMAIN dom_small_positive, dom_small;
