-- Test non-inheritable primary key constraints
-- primary key on inh parent does not recurse
CREATE TABLE parent(id int PRIMARY KEY, c1 int);
CREATE TABLE child (c2 int) INHERITS (parent);
-- unique constraint on inh parent does not recurse
ALTER TABLE parent ADD CONSTRAINT parent_uniq_c1 UNIQUE(c1);
\d+ parent
\d+ child
ALTER TABLE parent DROP CONSTRAINT parent_pkey;
\d+ parent
\d+ child
ALTER TABLE parent DROP CONSTRAINT parent_uniq_c1;
\d+ parent
\d+ child
-- Test combining alter table cmds with inherit #27263
ALTER TABLE child NO INHERIT parent, ADD COLUMN c3 int;
SELECT * FROM child;
DROP TABLE parent, child;

-- GH-33920: DELETE ... RETURNING through an inheritance parent whose child
-- has a different column layout.
CREATE TABLE inh_p (a INT, b TEXT);
CREATE TABLE inh_c (x TEXT) INHERITS (inh_p);
ALTER TABLE inh_p ADD COLUMN c BOOL;
INSERT INTO inh_p VALUES (1, 'parent', TRUE);
INSERT INTO inh_c (a, b, x, c) VALUES (2, 'child', 'x', FALSE), (3, 'child', 'x', TRUE);
WITH d AS (DELETE FROM inh_p RETURNING tableoid::regclass AS rel, *, NOT c AS nc)
SELECT * FROM d ORDER BY a;
DROP TABLE inh_p, inh_c;
