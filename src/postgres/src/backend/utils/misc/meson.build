# Copyright (c) 2022-2026, PostgreSQL Global Development Group

backend_sources += files(
  'conffiles.c',
  'guc.c',
  'guc_funcs.c',
  'guc_tables.c',
  'help_config.c',
  'injection_point.c',
  'pg_config.c',
  'pg_controldata.c',
  'pg_rusage.c',
  'ps_status.c',
  'queryenvironment.c',
  'rls.c',
  'sampling.c',
  'stack_depth.c',
  'superuser.c',
  'timeout.c',
  'tzparser.c',
)

guc_scan = custom_target('guc_scan',
  input: 'guc-file.l',
  output: 'guc-file.c',
  command: flex_cmd)
generated_sources += guc_scan

# so we don't need to add . as an include dir for the whole backend
backend_link_with += static_library('guc-file',
  guc_scan,
  dependencies: [backend_code],
  include_directories: include_directories('.'),
  kwargs: internal_lib_args,
)

install_data('postgresql.conf.sample',
  install_dir: dir_data,
)

# YB
backend_sources += files(
  'pg_yb_utils.c',
  'yb_ash.c',
  'yb_dist_trace.c',
  'yb_exceptions_for_func_pushdown.c',
  'yb_file_utils.c',
  'yb_guc_hooks.c',
  'yb_index_check.c',
  'yb_internal_conn.c',
  'yb_jumblefuncs.c',
  'yb_pg_conf_validator.c',
  'yb_qpm.c',
  'yb_query_diagnostics.c',
  'yb_tcmalloc_utils.c',
  'yb_ysql_conn_mgr_helper.c',
)
