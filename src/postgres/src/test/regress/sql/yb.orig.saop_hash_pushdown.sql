--
-- Hashed IN lists pushed down to DocDB.
-- For IN lists of 9 or more constants the planner sets hashfuncid, and DocDB then probes a hash
-- table built once per request instead of scanning the whole list for every row.  A Param array
-- gets hashfuncid when the executor substitutes its value.  Each filter must return the same rows
-- with and without pushdown, including the NULL cases, which the hash path handles separately.
--
CREATE TABLE saop_t (id int PRIMARY KEY, v int, t text, tc text COLLATE "C") SPLIT INTO 3 TABLETS;
INSERT INTO saop_t
    SELECT i, CASE WHEN i % 10 = 0 THEN NULL ELSE i END, 'v' || i, 'v' || i
    FROM generate_series(1, 1000) i;

-- Runs the filter with pushdown on and off and reports the row count and whether the rows match.
CREATE FUNCTION saop_check(pred text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE
    pushed int[];
    local int[];
BEGIN
    PERFORM set_config('yb_enable_saop_pushdown', 'on', true);
    EXECUTE format('SELECT array_agg(id ORDER BY id) FROM saop_t WHERE %s', pred) INTO pushed;
    PERFORM set_config('yb_enable_saop_pushdown', 'off', true);
    EXECUTE format('SELECT array_agg(id ORDER BY id) FROM saop_t WHERE %s', pred) INTO local;
    PERFORM set_config('yb_enable_saop_pushdown', 'on', true);
    RETURN format('%s rows, %s', coalesce(cardinality(pushed), 0),
                  CASE WHEN pushed IS NOT DISTINCT FROM local THEN 'same' ELSE 'DIFFERENT' END);
END $$;

-- The IN list is a Storage Filter, so DocDB evaluates it.
EXPLAIN (COSTS OFF) SELECT id FROM saop_t WHERE v IN (1, 2, 3, 4, 5, 6, 7, 8, 9);
-- So are filters without column references, which DocDB evaluates without a row context.
EXPLAIN (COSTS OFF) SELECT id FROM saop_t WHERE random() >= 0;
EXPLAIN (COSTS OFF) SELECT id FROM saop_t WHERE (random() * 0)::int IN (0, 1, 2, 3, 4, 5, 6, 7, 8);

SELECT pred, saop_check(pred) FROM (VALUES
    -- 8 elements: linear search; 9: hashed
    ('v IN (1, 2, 3, 4, 5, 6, 7, 8)'),
    ('v IN (1, 2, 3, 4, 5, 6, 7, 8, 9)'),
    ('v IN (1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 20, 30, 999, 1000, 5000)'),
    -- duplicates
    ('v IN (5, 5, 5, 5, 5, 5, 5, 5, 5, 6)'),
    -- NULL column values and NULL elements
    ('v IN (1, 2, 3, 4, 5, 6, 7, 8, 9, NULL)'),
    ('NOT (v IN (1, 2, 3, 4, 5, 6, 7, 8, 9, NULL))'),
    ('(v IN (1, 2, 3, 4, 5, 6, 7, 8, 9, NULL)) IS NULL'),
    ('(v IN (1, 2, 3, 4, 5, 6, 7, 8, 9)) IS NULL'),
    -- NOT IN
    ('v NOT IN (1, 2, 3, 4, 5, 6, 7, 8, 9)'),
    ('v NOT IN (1, 2, 3, 4, 5, 6, 7, 8, 9, NULL)'),
    ('(v NOT IN (1, 2, 3, 4, 5, 6, 7, 8, 9, NULL)) IS NULL'),
    ('v <> ALL (ARRAY[1, 2, 3, 4, 5, 6, 7, 8, 9])'),
    -- cross-type operator: int4 = int8 is not hashed
    ('v IN (1::int8, 2, 3, 4, 5, 6, 7, 8, 9)'),
    -- text, default and C collation
    ('t IN (''v1'', ''v2'', ''v3'', ''v4'', ''v5'', ''v6'', ''v7'', ''v8'', ''v9'', ''x'')'),
    ('tc IN (''v1'', ''v2'', ''v3'', ''v4'', ''v5'', ''v6'', ''v7'', ''v8'', ''v9'', ''x'')'),
    ('tc NOT IN (''v1'', ''v2'', ''v3'', ''v4'', ''v5'', ''v6'', ''v7'', ''v8'', ''v9'')'),
    -- combined with other conditions
    ('v IN (1, 2, 3, 4, 5, 6, 7, 8, 9) OR t IN (''v11'', ''v12'', ''v13'', ''v14'', ''v15'', ''v16'', ''v17'', ''v18'', ''v19'')'),
    ('v IN (1, 2, 3, 4, 5, 6, 7, 8, 9) AND id > 4'),
    -- no column references, without and with a hashed list
    ('random() >= 0'),
    ('(random() * 0)::int IN (0, 1, 2, 3, 4, 5, 6, 7, 8)'),
    ('(random() * 0)::int NOT IN (0, 1, 2, 3, 4, 5, 6, 7, 8)')
) AS c(pred);

-- = ANY($1) with a generic plan: the array is a Param until execution.
PREPARE any_param(int[]) AS SELECT array_agg(id ORDER BY id) FROM saop_t WHERE v = ANY($1);
PREPARE all_param(int[]) AS SELECT count(*) FROM saop_t WHERE v <> ALL ($1);
SET plan_cache_mode = force_generic_plan;
EXPLAIN (COSTS OFF) EXECUTE any_param('{1,2,3,4,5,6,7,8,9}');
EXECUTE any_param('{1,2,3,4,5,6,7,8,9,10,999}');
EXECUTE any_param('{1,2,3}');
EXECUTE any_param('{1,2,3,4,5,6,7,8,9,NULL}');
EXECUTE all_param('{1,2,3,4,5,6,7,8,9}');
EXECUTE all_param('{1,2,3,4,5,6,7,8,9,NULL}');
SET yb_enable_saop_pushdown = off;
EXECUTE any_param('{1,2,3,4,5,6,7,8,9,10,999}');
EXECUTE any_param('{1,2,3}');
EXECUTE any_param('{1,2,3,4,5,6,7,8,9,NULL}');
EXECUTE all_param('{1,2,3,4,5,6,7,8,9}');
EXECUTE all_param('{1,2,3,4,5,6,7,8,9,NULL}');
RESET yb_enable_saop_pushdown;
RESET plan_cache_mode;

DROP FUNCTION saop_check;
DROP TABLE saop_t;
