# Copyright (c) 2022-2026, PostgreSQL Global Development Group

pg_config_os = configure_file(
  output: 'pg_config_os.h',
  input: files('port/@0@.h'.format(portname)),
  install: true,
  install_dir: dir_include,
  copy: true,
)
configure_files += pg_config_os

pg_config = configure_file(
  output: 'pg_config.h',
  install: true,
  install_dir: dir_include,
  configuration: cdata,
)
configure_files += pg_config


config_paths_data = configuration_data()
config_paths_data.set_quoted('PGBINDIR', dir_prefix / dir_bin)
config_paths_data.set_quoted('PGSHAREDIR', dir_prefix / dir_data)
config_paths_data.set_quoted('SYSCONFDIR', dir_prefix / dir_sysconf)
config_paths_data.set_quoted('INCLUDEDIR', dir_prefix / dir_include)
config_paths_data.set_quoted('PKGINCLUDEDIR', dir_prefix / dir_include_pkg)
config_paths_data.set_quoted('INCLUDEDIRSERVER', dir_prefix / dir_include_server)
config_paths_data.set_quoted('LIBDIR', dir_prefix / dir_lib)
config_paths_data.set_quoted('PKGLIBDIR', dir_prefix / dir_lib_pkg)
config_paths_data.set_quoted('LOCALEDIR', dir_prefix / dir_locale)
config_paths_data.set_quoted('DOCDIR', dir_prefix / dir_doc)
config_paths_data.set_quoted('HTMLDIR', dir_prefix / dir_doc_html)
config_paths_data.set_quoted('MANDIR', dir_prefix / dir_man)


var_cc = ' '.join(cc.cmd_array())
var_cpp = ' '.join(cc.cmd_array() + ['-E'])
var_cflags = ' '.join(cflags + cflags_builtin + cflags_warn + get_option('c_args'))
if have_cxx
  var_cxx = ' '.join(cxx.cmd_array())
  var_cxxflags = ' '.join(cxxflags + cxxflags_builtin + cxxflags_warn + get_option('cpp_args'))
else
  # Default to 'g++' so that PGXS users get a clear "g++ not found"
  # error when building C++ extensions.  Otherwise, they'd get a
  # confusing error because no binary is specified in the build
  # commands and the first flag would be interpreted as the program.
  var_cxx = 'g++'
  var_cxxflags = ''
endif
var_cppflags = ' '.join(cppflags)
# YB: werror=true makes the build use -Werror without putting it into the
# compiler checks; extensions built with PGXS get it from CFLAGS, as they do
# on the configure path.
if get_option('werror')
  var_cflags += ' -Werror'
  var_cxxflags += ' -Werror'
endif
var_cflags_sl = ' '.join(cc.get_supported_arguments('-fPIC'))
# explicitly add -Wl,--as-needed, normally added by meson, but we want it for
# PGXS compatibility
var_ldflags = ' '.join(
  ldflags
  + cc.get_supported_link_arguments('-Wl,--as-needed')
  + get_option('c_link_args')
)
var_ldflags_sl = ''.join(ldflags_sl)
var_ldflags_ex = '' # FIXME

# YB: as configure sets it.
var_ldflags_ex = ' '.join(yb_exe_ldflags_ex)

# YB: configure appends the --with-libraries directories (extra_lib_dirs) and
# the -L directories of libxml2, lz4 and zstd to LDFLAGS, so PGXS links search
# them for the libraries in LIBS.  Do the same.
yb_ldflags_lib_dirs = get_option('extra_lib_dirs')
foreach dep : [libxml, lz4, zstd]
  if dep.found() and dep.type_name() == 'pkgconfig'
    yb_ldflags_lib_dirs += dep.get_variable(pkgconfig: 'libdir')
  endif
endforeach
foreach dir : yb_ldflags_lib_dirs
  var_ldflags += ' -L' + dir
endforeach

# FIXME - some extensions might directly use symbols from one of libs. If
# that symbol isn't used by postgres, and statically linked, it'll cause an
# undefined symbol at runtime. And obviously it'll cause problems for
# executables, although those are probably less common.
var_libs = ''

# YB: what configure puts in LIBS, in configure's order: PGXS links programs
# with $(LIBS), and pg_config --libs reports it.  A dependency can't be turned
# into flags in meson.build, so this names the libraries configure's checks
# find.
yb_libs = []
yb_libs += lz4.found() ? ['-llz4'] : []
yb_libs += libxml.found() ? ['-lxml2'] : []
yb_libs += ssl_library == 'openssl' ? ['-lssl', '-lcrypto'] : []
yb_libs += gssapi.found() ? ['-lgssapi_krb5'] : []
yb_libs += zlib.found() ? ['-lz'] : []
if readline.found()
  yb_libs += readline.name() in ['libedit', 'edit'] ? '-ledit' : '-lreadline'
endif
yb_libs += cc.find_library('m', required: false).found() ? ['-lm'] : []
var_libs = ' '.join(yb_libs)


pg_config_paths = configure_file(
  output: 'pg_config_paths.h',
  configuration: config_paths_data,
  install: false,
)
configure_files += pg_config_paths

install_headers(
  'pg_config_manual.h',
  'postgres_ext.h',
)

install_headers(
  'libpq/libpq-fs.h',
  install_dir: dir_include / 'libpq',
)

install_headers(
  'c.h',
  'port.h',
  'postgres_fe.h',
  install_dir: dir_include_internal,
)

install_headers(
  'libpq/pqcomm.h',
  'libpq/protocol.h',
  install_dir: dir_include_internal / 'libpq',
)

install_headers(
  'c.h',
  'fmgr.h',
  'funcapi.h',
  'getopt_long.h',
  'miscadmin.h',
  'pg_config_manual.h',
  'pg_getopt.h',
  'pg_trace.h',
  'pgstat.h',
  'pgtar.h',
  'pgtime.h',
  'port.h',
  'postgres.h',
  'postgres_ext.h',
  'postgres_fe.h',
  'varatt.h',
  'windowapi.h',
  pg_config_os,
  pg_config,
  install_dir: dir_include_server,
)

# YB: the make install copies every top-level header into the server include
# dir; these are the YB ones.
install_headers(
  'pg_yb_utils.h',
  'yb_ash.h',
  'yb_dist_trace.h',
  'yb_file_utils.h',
  'yb_internal_conn.h',
  'yb_qpm.h',
  'yb_query_diagnostics.h',
  'yb_tcmalloc_utils.h',
  'yb_terminated_queries.h',
  'yb_ysql_conn_mgr_helper.h',
  'ybctid.h',
  install_dir: dir_include_server,
)

subdir('catalog')
subdir('nodes')
subdir('pch')
subdir('storage')
subdir('utils')

header_subdirs = [
  'access',
  'archive',
  'catalog',
  'bootstrap',
  'commands',
  'common',
  'datatype',
  'executor',
  'fe_utils',
  'foreign',
  'jit',
  'lib',
  'libpq',
  'mb',
  'nodes',
  'optimizer',
  'parser',
  'partitioning',
  'postmaster',
  'regex',
  'replication',
  'rewrite',
  'statistics',
  'storage',
  'tcop',
  'snowball',
  'tsearch',
  'utils',
  'port',
  'portability',
]

# YB
header_subdirs += [
  'ybgate',
]

# XXX: installing headers this way has the danger of installing editor files
# etc, unfortunately install_subdir() doesn't allow including / excluding by
# pattern currently.
foreach d : header_subdirs
  if d == 'catalog'
    continue
  endif
  install_subdir(d, install_dir: dir_include_server,
                 exclude_files: ['.gitignore', 'meson.build'])
endforeach

install_subdir('catalog',
  install_dir: dir_include_server,
  exclude_files: [
    '.gitignore',
    'Makefile',
    'README',
    'duplicate_oids',
    'meson.build',
    'reformat_dat_file.pl',
    'renumber_oids.pl',
    'unused_oids',
  ] + bki_data,
)

# YB: install the YugabyteDB headers that the YB-modified server headers include
# (e.g. utils/elog.h includes yb/yql/pggate/util/ybc_util.h), so that
# extensions build against an installed tree.  Keep in sync with
# YB_PGGATE_HEADERS in Makefile.
yb_pggate_srcdir = yb_src_root / 'src/yb/yql/pggate'
install_data(
  yb_pggate_srcdir / 'pg_metrics_list.h',
  yb_pggate_srcdir / 'ybc_dist_trace.h',
  yb_pggate_srcdir / 'ybc_gflags.h',
  yb_pggate_srcdir / 'ybc_pg_typedefs.h',
  yb_pggate_srcdir / 'ybc_pggate.h',
  install_dir: dir_include_server / 'yb/yql/pggate',
)
install_data(
  yb_pggate_srcdir / 'util/ybc_guc.h',
  yb_pggate_srcdir / 'util/ybc_util.h',
  install_dir: dir_include_server / 'yb/yql/pggate/util',
)
install_data(
  yb_pggate_srcdir / 'webserver/ybc_pg_webserver_wrapper.h',
  install_dir: dir_include_server / 'yb/yql/pggate/webserver',
)

# autoconf generates the file there, ensure we get a conflict
generated_sources_ac += {'src/include': ['stamp-h']}


# Instead of having targets depending directly on a list of all generated
# headers, have them depend on a stamp files for all of them. Dependencies on
# headers are implemented as order-only dependencies in meson (and then using
# compiler generated dependencies during incremental rebuilds ). The benefit
# of using a stamp file is that it makes ninja.build considerably smaller and
# meson setup faster, as otherwise the list of headers is repeated for every C
# file, bloating build.ninja by ~2x.
generated_headers_stamp = custom_target('generated-headers-stamp.h',
  output: 'generated-headers-stamp.h',
  input: generated_headers,
  command: stamp_cmd,
)

generated_backend_headers_stamp = custom_target('generated-backend-headers-stamp.h',
  output: 'generated-backend-headers-stamp.h',
  input: generated_backend_headers,
  depends: generated_headers_stamp,
  command: stamp_cmd,
)
