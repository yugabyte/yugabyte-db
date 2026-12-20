BEGIN;
  SET LOCAL yb_non_ddl_txn_for_sys_tables_allowed TO true;

  INSERT INTO pg_catalog.pg_proc (
    oid, proname, pronamespace, proowner, prolang, procost, prorows, provariadic,
    prosupport, prokind, prosecdef, proleakproof, proisstrict, proretset,
    provolatile, proparallel, pronargs, pronargdefaults, prorettype, proargtypes,
    proallargtypes, proargmodes, proargnames, proargdefaults, protrftypes,
    prosrc, probin, prosqlbody, proconfig, proacl) VALUES
    (8130, 'yb_cdc_safe_time', 11, 10, 12, 1, 0, 0, '-', 'f',
     false, false, true, false, 'v', 'r', 0, 0, 1184, '',
     NULL, NULL, NULL, NULL, NULL,
     'yb_cdc_safe_time', NULL, NULL, NULL, NULL)
  ON CONFLICT DO NOTHING;

  INSERT INTO pg_catalog.pg_description (
    objoid, classoid, objsubid, description
  ) VALUES (
    8130, 1255, 0,
    'CDC safe time of the current database: every change committed up to it is in its CDC table'
  ) ON CONFLICT DO NOTHING;
COMMIT;
