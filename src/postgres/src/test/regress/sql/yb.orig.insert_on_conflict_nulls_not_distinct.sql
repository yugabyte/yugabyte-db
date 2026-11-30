--
-- Batched INSERT ... ON CONFLICT reads the conflicting rows of an arbiter index
-- in one request.  For a NULLS NOT DISTINCT index, that request must find the
-- rows whose key has NULL in a range column, for every NULL ordering of the
-- column (GH #34553).
--
SET yb_insert_on_conflict_read_batch_size = 1024;

--- Multicolumn index: the batch read is a row IN.
CREATE TABLE ioc_nnd (k int PRIMARY KEY, a int, b int, c int);
INSERT INTO ioc_nnd VALUES (1, NULL, 1), (2, 1, 5), (3, 1, NULL), (4, 7, 7), (5, NULL, NULL);
-- Rows 14 and 16 do not conflict.  The other rows do.
\set do_nothing 'INSERT INTO ioc_nnd VALUES (11, NULL, 1), (12, 1, 5), (13, 1, NULL), (14, 0, NULL), (15, 7, 7), (16, NULL, 8), (17, NULL, NULL) ON CONFLICT (a, b) DO NOTHING'
-- Rows 24 and 26 do not conflict.  The other rows do.
\set do_update 'INSERT INTO ioc_nnd VALUES (21, NULL, 1), (22, 1, 5), (23, 1, NULL), (24, 2, NULL), (25, 7, 7), (26, NULL, 9), (27, NULL, NULL) ON CONFLICT (a, b) DO UPDATE SET c = EXCLUDED.k'

CREATE UNIQUE INDEX NONCONCURRENTLY ioc_nnd_idx ON ioc_nnd (a ASC, b ASC) NULLS NOT DISTINCT;
BEGIN;
:do_nothing;
:do_update;
SELECT * FROM ioc_nnd ORDER BY k;
ROLLBACK;
DROP INDEX ioc_nnd_idx;

CREATE UNIQUE INDEX NONCONCURRENTLY ioc_nnd_idx ON ioc_nnd (a DESC, b ASC) NULLS NOT DISTINCT;
BEGIN;
:do_nothing;
:do_update;
SELECT * FROM ioc_nnd ORDER BY k;
ROLLBACK;
DROP INDEX ioc_nnd_idx;

CREATE UNIQUE INDEX NONCONCURRENTLY ioc_nnd_idx ON ioc_nnd (a ASC NULLS FIRST, b DESC NULLS LAST) NULLS NOT DISTINCT;
BEGIN;
:do_nothing;
:do_update;
SELECT * FROM ioc_nnd ORDER BY k;
ROLLBACK;
DROP INDEX ioc_nnd_idx;

CREATE UNIQUE INDEX NONCONCURRENTLY ioc_nnd_idx ON ioc_nnd (a HASH, b ASC) NULLS NOT DISTINCT;
BEGIN;
:do_nothing;
:do_update;
SELECT * FROM ioc_nnd ORDER BY k;
ROLLBACK;
DROP INDEX ioc_nnd_idx;

CREATE UNIQUE INDEX NONCONCURRENTLY ioc_nnd_idx ON ioc_nnd (a HASH, b DESC NULLS LAST) NULLS NOT DISTINCT;
BEGIN;
:do_nothing;
:do_update;
SELECT * FROM ioc_nnd ORDER BY k;
ROLLBACK;
DROP INDEX ioc_nnd_idx;

DROP TABLE ioc_nnd;

--- Single column index: the batch read is a scalar IN.
CREATE TABLE ioc_nnd1 (k int PRIMARY KEY, a int, c int);
INSERT INTO ioc_nnd1 VALUES (1, NULL), (2, 5), (3, 9);
-- Rows 13 and 15 do not conflict.  The other rows do.
\set do_nothing 'INSERT INTO ioc_nnd1 VALUES (11, NULL), (12, 5), (13, 3), (14, 9), (15, 12) ON CONFLICT (a) DO NOTHING'
-- Rows 23 and 25 do not conflict.  The other rows do.
\set do_update 'INSERT INTO ioc_nnd1 VALUES (21, NULL), (22, 5), (23, 4), (24, 9), (25, 13) ON CONFLICT (a) DO UPDATE SET c = EXCLUDED.k'

CREATE UNIQUE INDEX NONCONCURRENTLY ioc_nnd1_idx ON ioc_nnd1 (a ASC) NULLS NOT DISTINCT;
BEGIN;
:do_nothing;
:do_update;
SELECT * FROM ioc_nnd1 ORDER BY k;
ROLLBACK;
DROP INDEX ioc_nnd1_idx;

CREATE UNIQUE INDEX NONCONCURRENTLY ioc_nnd1_idx ON ioc_nnd1 (a DESC) NULLS NOT DISTINCT;
BEGIN;
:do_nothing;
:do_update;
SELECT * FROM ioc_nnd1 ORDER BY k;
ROLLBACK;
DROP INDEX ioc_nnd1_idx;

CREATE UNIQUE INDEX NONCONCURRENTLY ioc_nnd1_idx ON ioc_nnd1 (a ASC NULLS FIRST) NULLS NOT DISTINCT;
BEGIN;
:do_nothing;
:do_update;
SELECT * FROM ioc_nnd1 ORDER BY k;
ROLLBACK;
DROP INDEX ioc_nnd1_idx;

CREATE UNIQUE INDEX NONCONCURRENTLY ioc_nnd1_idx ON ioc_nnd1 (a DESC NULLS LAST) NULLS NOT DISTINCT;
BEGIN;
:do_nothing;
:do_update;
SELECT * FROM ioc_nnd1 ORDER BY k;
ROLLBACK;
DROP INDEX ioc_nnd1_idx;

DROP TABLE ioc_nnd1;
