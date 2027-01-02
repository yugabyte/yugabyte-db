# Copyright (c) YugabyteDB, Inc.

backend_sources += files(
  'ybgate_api.c',
  'ybgate_status.c',
)

if get_option('yb_build_tests')
  backend_sources += files('ybgate_api-test.c')
endif
