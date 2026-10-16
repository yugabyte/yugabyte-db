--
-- Index scan-key pushdown for domain-typed columns (#26726)
--
-- A domain is stored exactly like its base type, so an indexed domain column
-- should bind scan keys exactly like a column of that base type.  Cases are
-- grouped by what they demonstrate:
--
--   Group 1  pushdown gained     -- expect no "Rows Removed by Index Recheck"
--   Group 2  value does not fit  -- expect correct rows, never a narrowed value
--   Group 3  nothing else moved  -- expect the domain to match its raw twin
--
-- Each case runs against a domain table and then against its raw base-type
-- twin.  A domain column always shows a ::type relabel in the index condition
-- whether or not the condition was pushed down, so the signal to read is
-- "Rows Removed by Index Recheck", not the relabel.
--
\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/parameterized_query.sql'
\i :filename

\set explain_analyze 'EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF)'
SET enable_seqscan = off;

-- Domains are created once here and reused by every group below.
CREATE DOMAIN dom_i2  AS int2;
CREATE DOMAIN dom_i4  AS int4;
CREATE DOMAIN dom_i8  AS int8;
CREATE DOMAIN dom_txt AS text;
CREATE DOMAIN dom_vc  AS varchar(8);
CREATE DOMAIN dom_bpc AS char(8);
CREATE DOMAIN dom_f4  AS float4;

CREATE TABLE dom_int2(k dom_i2,     v int, PRIMARY KEY(k ASC));
CREATE TABLE dom_int4(k dom_i4,     v int, PRIMARY KEY(k ASC));
CREATE TABLE dom_int8(k dom_i8,     v int, PRIMARY KEY(k ASC));
CREATE TABLE raw_int2(k int2,       v int, PRIMARY KEY(k ASC));
CREATE TABLE raw_int4(k int4,       v int, PRIMARY KEY(k ASC));
CREATE TABLE raw_int8(k int8,       v int, PRIMARY KEY(k ASC));
CREATE TABLE dom_text(k dom_txt,    v int, PRIMARY KEY(k ASC));
CREATE TABLE dom_vchr(k dom_vc,     v int, PRIMARY KEY(k ASC));
CREATE TABLE dom_bchr(k dom_bpc,    v int, PRIMARY KEY(k ASC));
CREATE TABLE raw_text(k text,       v int, PRIMARY KEY(k ASC));
CREATE TABLE raw_vchr(k varchar(8), v int, PRIMARY KEY(k ASC));
CREATE TABLE raw_bchr(k char(8),    v int, PRIMARY KEY(k ASC));

INSERT INTO dom_int2 SELECT i, i FROM generate_series(1, 10) i;
INSERT INTO dom_int4 SELECT i, i FROM generate_series(1, 10) i;
INSERT INTO dom_int8 SELECT i, i FROM generate_series(1, 10) i;
INSERT INTO raw_int2 SELECT i, i FROM generate_series(1, 10) i;
INSERT INTO raw_int4 SELECT i, i FROM generate_series(1, 10) i;
INSERT INTO raw_int8 SELECT i, i FROM generate_series(1, 10) i;
INSERT INTO dom_text SELECT lpad(i::text, 2, '0'), i FROM generate_series(1, 10) i;
INSERT INTO dom_vchr SELECT lpad(i::text, 2, '0'), i FROM generate_series(1, 10) i;
INSERT INTO dom_bchr SELECT lpad(i::text, 2, '0'), i FROM generate_series(1, 10) i;
INSERT INTO raw_text SELECT lpad(i::text, 2, '0'), i FROM generate_series(1, 10) i;
INSERT INTO raw_vchr SELECT lpad(i::text, 2, '0'), i FROM generate_series(1, 10) i;
INSERT INTO raw_bchr SELECT lpad(i::text, 2, '0'), i FROM generate_series(1, 10) i;

--- ------- ---
--- Group 1 --- pushdown gained: none of these should recheck
--- ------- ---

--- 1.1 - 1.3: every integer column type against every integer value type.
\set R1 'int2'
\set R2 'int4'
\set R3 'int8'
\set Q1 'dom_int2'
\set Q2 'dom_int4'
\set Q3 'dom_int8'

\set query ':explain_analyze SELECT * FROM :Q WHERE k = 5:::R;'
\i :run_query
\set query ':explain_analyze SELECT * FROM :Q WHERE k > 3:::R AND k < 7:::R;'
\i :run_query
\set query ':explain_analyze SELECT * FROM :Q WHERE k = ANY(ARRAY[1, 2, 3]:::R[]);'
\i :run_query

--- the raw base-type twins, which must behave the same way
\set Q1 'raw_int2'
\set Q2 'raw_int4'
\set Q3 'raw_int8'
\set query ':explain_analyze SELECT * FROM :Q WHERE k = 5:::R;'
\i :run_query
\set query ':explain_analyze SELECT * FROM :Q WHERE k > 3:::R AND k < 7:::R;'
\i :run_query
\set query ':explain_analyze SELECT * FROM :Q WHERE k = ANY(ARRAY[1, 2, 3]:::R[]);'
\i :run_query

--- 1.4: the text family.  Seven of the nine pairs push down.  The other two,
--- a varchar column against a bpchar value and a char column against a text
--- value, have no operator in PostgreSQL, so it casts the column instead:
---   (k)::bpchar = '05'::bpchar
---   (k)::text = '05'::text
--- The index is sorted by the column's own type and cannot serve a cast column,
--- so these run as a Seq Scan.  On a raw column DocDB applies the filter
--- ("Storage Filter"), on a domain column Postgres does ("Filter"), a separate
--- expression pushdown gap that this change does not address.
\set R1 'text'
\set R2 'varchar'
\set R3 'bpchar'
\set Q1 'dom_text'
\set Q2 'dom_vchr'
\set Q3 'dom_bchr'

\set query ':explain_analyze SELECT * FROM :Q WHERE k = ''05'':::R;'
\i :run_query
\set query ':explain_analyze SELECT * FROM :Q WHERE k >= ''08'':::R;'
\i :run_query
\set query ':explain_analyze SELECT * FROM :Q WHERE k = ANY(ARRAY[''02'', ''05'', ''09'']:::R[]);'
\i :run_query

\set Q1 'raw_text'
\set Q2 'raw_vchr'
\set Q3 'raw_bchr'
\set query ':explain_analyze SELECT * FROM :Q WHERE k = ''05'':::R;'
\i :run_query
\set query ':explain_analyze SELECT * FROM :Q WHERE k >= ''08'':::R;'
\i :run_query
\set query ':explain_analyze SELECT * FROM :Q WHERE k = ANY(ARRAY[''02'', ''05'', ''09'']:::R[]);'
\i :run_query

--- 1.5: char(8) is blank padded, so the stored key is '05      '.  An unpadded
--- value must still match, on the domain and on the raw column alike.
\unset Q3
\set Q1 'dom_bchr'
\set Q2 'raw_bchr'
\set query ':explain_analyze SELECT * FROM :Q WHERE k = ''05'';'
\i :run_query

--- 1.6: row comparison
CREATE TABLE dom_row(a dom_i4, b dom_i4, v int, PRIMARY KEY(a ASC, b ASC));
CREATE TABLE raw_row(a int4,   b int4,   v int, PRIMARY KEY(a ASC, b ASC));
INSERT INTO dom_row SELECT i, i, i FROM generate_series(1, 10) i;
INSERT INTO raw_row SELECT i, i, i FROM generate_series(1, 10) i;
\set R1 'int2'
\set R2 'int4'
\set R3 'int8'
\set Q1 'dom_row'
\set Q2 'raw_row'
\set query ':explain_analyze SELECT * FROM :Q WHERE (a, b) <= (3:::R, 3:::R);'
\i :run_query

--- 1.7: a hash key binds only when every hash column has a condition, so a
--- domain hash column used to leave the whole key unbound
CREATE TABLE dom_hash(h1 dom_i2, h2 dom_i2, v int, PRIMARY KEY((h1, h2) HASH));
CREATE TABLE raw_hash(h1 int2,   h2 int2,   v int, PRIMARY KEY((h1, h2) HASH));
INSERT INTO dom_hash SELECT i, i, i FROM generate_series(1, 10) i;
INSERT INTO raw_hash SELECT i, i, i FROM generate_series(1, 10) i;
\set Q1 'dom_hash'
\set Q2 'raw_hash'
\set query ':explain_analyze SELECT * FROM :Q WHERE h1 = 5::int2 AND h2 = 5::int2;'
\i :run_query

--- ------- ---
--- Group 2 --- values that do not fit the column
--- ------- ---

--- A value too wide for the column must never be narrowed and then matched
--- against a key that happens to exist.  65541 would become 5 and 4294967299
--- would become 3 if they were truncated, and both of those keys hold a row,
--- so a wrong answer would be visible here.  Plans print first, then the rows.
\set P1 ':explain_analyze'
\set P2
\set Q1 'dom_int2'
\set Q2 'raw_int2'
\set query ':P SELECT * FROM :Q WHERE k = 65541;'
\i :run_query
\set query ':P SELECT * FROM :Q WHERE k = 4294967299;'
\i :run_query
--- an inequality cannot skip the read, so it reads and rechecks every row
\set query ':P SELECT * FROM :Q WHERE k > 65541;'
\i :run_query
--- in a list, only the out-of-range element is dropped: 3 must still be found
\set query ':P SELECT * FROM :Q WHERE k = ANY(ARRAY[3, 65541]::int4[]);'
\i :run_query

\set Q1 'dom_int4'
\set Q2 'raw_int4'
\set query ':P SELECT * FROM :Q WHERE k = 4294967299;'
\i :run_query
\set query ':P SELECT * FROM :Q WHERE k > 4294967299;'
\i :run_query
\set query ':P SELECT * FROM :Q WHERE k = ANY(ARRAY[3, 4294967299]::int8[]);'
\i :run_query

--- a row comparison stops binding at the first value that does not fit, so
--- the bound is never narrowed: 4294967299 would become 3
\set Q1 'dom_row'
\set Q2 'raw_row'
\set query ':P SELECT * FROM :Q WHERE (a, b) >= (4294967299, 1);'
\i :run_query
\set query ':P SELECT * FROM :Q WHERE (a, b) <= (4294967299, 1);'
\i :run_query

--- A value too long for a varchar or char column is a different situation, and
--- the difference is intentional: text is stored whole rather than narrowed, so
--- an over-long value is simply a key that no row can hold.  It is pushed down
--- and matches nothing, which is why no length check is needed for these types.
\set Q1 'dom_vchr'
\set Q2 'raw_vchr'
\set query ':P SELECT * FROM :Q WHERE k = ''0123456789''::text;'
\i :run_query
\set query ':P SELECT * FROM :Q WHERE k = ANY(ARRAY[''05'', ''0123456789'']::text[]);'
\i :run_query
\set Q1 'dom_bchr'
\set Q2 'raw_bchr'
\set query ':P SELECT * FROM :Q WHERE k = ''0123456789''::bpchar;'
\i :run_query

--- Row IN from a batched nested loop join whose outer values are wider than the
--- key columns.  The (65541, 65541) tuple cannot fit, so it is dropped from the
--- batch rather than narrowed to (5, 5), and only (3, 3) is looked up.
CREATE TABLE dom_row_i2(a dom_i2, b dom_i2, v int, PRIMARY KEY(a ASC, b ASC));
CREATE TABLE raw_row_i2(a int2,   b int2,   v int, PRIMARY KEY(a ASC, b ASC));
INSERT INTO dom_row_i2 SELECT i, i, i FROM generate_series(1, 10) i;
INSERT INTO raw_row_i2 SELECT i, i, i FROM generate_series(1, 10) i;
CREATE TABLE bnl_outer_wide(x int, y int);
INSERT INTO bnl_outer_wide VALUES (3, 3), (65541, 65541);
SET yb_prefer_bnl = on;
SET yb_bnl_batch_size = 3;
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SET enable_nestloop = off;
\set Q1 'dom_row_i2'
\set Q2 'raw_row_i2'
\set query ':P SELECT i.* FROM bnl_outer_wide o JOIN :Q i ON i.a = o.x AND i.b = o.y;'
\i :run_query
RESET yb_prefer_bnl;
RESET yb_bnl_batch_size;
RESET enable_hashjoin;
RESET enable_mergejoin;
RESET enable_nestloop;
\unset P1
\unset P2

--- ------- ---
--- Group 3 --- nothing else moved
--- ------- ---

--- 3.1: IS NULL and IS NOT NULL carry no comparison value at all
CREATE TABLE dom_null(pad int, k dom_i4, s serial PRIMARY KEY);
CREATE TABLE raw_null(pad int, k int4,   s serial PRIMARY KEY);
CREATE INDEX ON dom_null(k ASC);
CREATE INDEX ON raw_null(k ASC);
INSERT INTO dom_null
  SELECT i, CASE WHEN i % 2 = 0 THEN NULL ELSE i END FROM generate_series(1, 10) i;
INSERT INTO raw_null
  SELECT i, CASE WHEN i % 2 = 0 THEN NULL ELSE i END FROM generate_series(1, 10) i;
\set Q1 'dom_null'
\set Q2 'raw_null'
\set query ':explain_analyze SELECT * FROM :Q WHERE k IS NULL;'
\i :run_query
\set query ':explain_analyze SELECT * FROM :Q WHERE k IS NOT NULL;'
\i :run_query

--- 3.2: yb_hash_code() takes the column itself rather than a comparison value
\set Q1 'dom_hash'
\set Q2 'raw_hash'
\set query ':explain_analyze SELECT * FROM :Q WHERE yb_hash_code(h1, h2) <= 32767;'
\i :run_query

--- 3.3: only user-defined domains are in scope.  The domains that ship with
--- information_schema keep the older behaviour of rechecking instead of pushing
--- down; the answer is still correct, just fetched the slow way.
CREATE TABLE dom_initdb(k information_schema.cardinal_number, v int, PRIMARY KEY(k ASC));
INSERT INTO dom_initdb SELECT i, i FROM generate_series(1, 10) i;
:explain_analyze SELECT * FROM dom_initdb WHERE k = 5;
SELECT * FROM dom_initdb WHERE k = 5;

--- 3.4: row IN with key columns as wide as the outer values.  It was pushed
--- down before this change too, and no tuple needs dropping.
CREATE TABLE bnl_outer(x int, y int);
INSERT INTO bnl_outer VALUES (1, 1), (2, 2), (3, 3);
SET yb_prefer_bnl = on;
SET yb_bnl_batch_size = 3;
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SET enable_nestloop = off;
\set Q1 'dom_row'
\set Q2 'raw_row'
\set query ':explain_analyze SELECT i.* FROM bnl_outer o JOIN :Q i ON i.a = o.x AND i.b = o.y;'
\i :run_query
RESET yb_prefer_bnl;
RESET yb_bnl_batch_size;
RESET enable_hashjoin;
RESET enable_mergejoin;
RESET enable_nestloop;

--- 3.5: no new type pair is accepted.  float4 against a float8 value still
--- rechecks, on the domain and on the raw column alike.
CREATE TABLE dom_flt4(k dom_f4, v int, PRIMARY KEY(k ASC));
CREATE TABLE raw_flt4(k float4, v int, PRIMARY KEY(k ASC));
INSERT INTO dom_flt4 SELECT i, i FROM generate_series(1, 10) i;
INSERT INTO raw_flt4 SELECT i, i FROM generate_series(1, 10) i;
\set Q1 'dom_flt4'
\set Q2 'raw_flt4'
\set query ':explain_analyze SELECT * FROM :Q WHERE k = 5::float8;'
\i :run_query

DROP TABLE dom_int2, dom_int4, dom_int8, raw_int2, raw_int4, raw_int8;
DROP TABLE dom_text, dom_vchr, dom_bchr, raw_text, raw_vchr, raw_bchr;
DROP TABLE dom_row, raw_row, bnl_outer, dom_null, raw_null;
DROP TABLE dom_row_i2, raw_row_i2, bnl_outer_wide;
DROP TABLE dom_hash, raw_hash, dom_initdb, dom_flt4, raw_flt4;
DROP DOMAIN dom_i2, dom_i4, dom_i8, dom_txt, dom_vc, dom_bpc, dom_f4;
