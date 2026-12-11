--
-- The citext versions a PG 15 release can have reach the default version
-- through ALTER EXTENSION UPDATE, with the same objects as a fresh install:
--   1.6         releases without #36118, also what pg_upgrade restores
--   1.6-yb-1.0  releases with #36118
-- Upstream 1.7 and 1.8 have no lsm citext_ops, so they are not installable.
-- citext--1.7--1.8.sql is installed only so that a database at 1.7 can update.
--

-- The earlier tests leave citext installed, so use a database of its own
\set orig_db :DBNAME
CREATE DATABASE citext_upgrade_paths;
\c citext_upgrade_paths

-- citext's member objects, with the definition of each function
\set objects 'SELECT pg_describe_object(d.classid, d.objid, 0) AS obj, (SELECT pg_get_functiondef(p.oid) FROM pg_proc p WHERE p.oid = d.objid AND p.prokind <> ''a'') AS def FROM pg_depend d JOIN pg_extension e ON e.oid = d.refobjid WHERE d.refclassid = ''pg_extension''::regclass AND d.deptype = ''e'' AND e.extname = ''citext'''
-- Rows that differ from the fresh install
\set diff '(:objects EXCEPT SELECT * FROM fresh) UNION ALL (SELECT * FROM fresh EXCEPT :objects)'
-- 1 and a B when citext's operator class decides; 2 and B a when bytes do
\set semantics 'SELECT (SELECT count(DISTINCT x) FROM (VALUES (''a''::citext), (''A'')) v(x)) AS distinct_count, (SELECT string_agg(x::text, '' '' ORDER BY x) FROM (VALUES (''B''::citext), (''a'')) v(x)) AS sorted'

CREATE EXTENSION citext;
SELECT extversion FROM pg_extension WHERE extname = 'citext';
SELECT amname, opcname, opcdefault
  FROM pg_opclass c JOIN pg_am a ON a.oid = c.opcmethod
  WHERE opcintype = 'citext'::regtype
  ORDER BY amname, opcname;
:semantics;
CREATE TEMP TABLE fresh AS :objects;
DROP EXTENSION citext;

CREATE EXTENSION citext VERSION '1.6';
:semantics;
ALTER EXTENSION citext UPDATE;
SELECT extversion FROM pg_extension WHERE extname = 'citext';
:diff;
:semantics;
DROP EXTENSION citext;

CREATE EXTENSION citext VERSION '1.6-yb-1.0';
ALTER EXTENSION citext UPDATE;
SELECT extversion FROM pg_extension WHERE extname = 'citext';
:diff;
:semantics;
DROP EXTENSION citext;

CREATE EXTENSION citext VERSION '1.7';
CREATE EXTENSION citext VERSION '1.8';

\c :orig_db
DROP DATABASE citext_upgrade_paths;
