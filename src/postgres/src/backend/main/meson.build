# Copyright (c) 2022-2026, PostgreSQL Global Development Group

main_file = files('main.c')
backend_sources += main_file

# YB: main() is in main_cpp_wrapper.cc; it calls PostgresServerProcessMain()
# in main.c.
backend_sources += files('main_cpp_wrapper.cc')
