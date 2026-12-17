# Copyright (c) 2022-2026, PostgreSQL Global Development Group

backend_build_deps = [backend_code]
backend_sources = []
backend_link_with = [pgport_srv, common_srv]

generated_backend_sources = []
post_export_backend_sources = []

subdir('access')
subdir('archive')
subdir('backup')
subdir('bootstrap')
subdir('catalog')
subdir('commands')
subdir('executor')
subdir('foreign')
subdir('jit')
subdir('lib')
subdir('libpq')
subdir('main')
subdir('nodes')
subdir('optimizer')
subdir('parser')
subdir('partitioning')
subdir('port')
subdir('postmaster')
subdir('regex')
subdir('replication')
subdir('rewrite')
subdir('statistics')
subdir('storage')
subdir('tcop')
subdir('tsearch')
subdir('utils')

# YB
subdir('ybgate')
subdir('yb_online_schema_change')

subdir('po', if_found: libintl)


backend_link_args = []
backend_link_depends = []

# YB: src/backend/common.mk adds this for the backend.
backend_build_deps += declare_dependency(
  compile_args: cc.get_supported_arguments('-Wno-tautological-type-limit-compare'))

# YB: the backend calls into the YB C++ libraries.
yb_backend_link_args = [
  '-L' + yb_lib_dir, '-lyb_util', '-lyb_pggate', '-lyb_pggate_util',
]


# On Windows also make the backend depend on dbghelp, for backtrace support
if host_system == 'windows' and cc.get_id() == 'msvc'
  backend_build_deps += cc.find_library('dbghelp')
endif


# On windows when compiling with msvc we need to make postgres export all its
# symbols so that extension libraries can use them. For that we need to scan
# the constituting objects and generate a file specifying all the functions as
# exported (variables need an "import" declaration in the header, hence
# PGDLLEXPORT, but functions work without that, due to import libraries
# basically being trampolines).
#
# For dtrace probes we need to invoke dtrace on all input files, before
# linking the final executable (see more below).
#
#
# On meson there's currently no easy way to do this that I found. So we build
# a static library with all the input objects, run our script to generate
# exports, and build the final executable using that static library
#
# We could do that only if either dtrace or msvc is in use, but it seems
# easier to just always do so.
#
# Can't name the static library 'postgres', because msbuild ends up with a
# conflict for the .pdb file otherwise.

postgres_lib = static_library('postgres_lib',
  backend_sources + timezone_sources + generated_backend_sources,
  link_whole: backend_link_with,
  dependencies: backend_build_deps,
  c_pch: pch_postgres_h,
  kwargs: internal_lib_args,
)

if cc.get_id() == 'msvc'
  postgres_def = custom_target('postgres.def',
    command: [perl, files('../tools/msvc_gendef.pl'),
              '--arch', host_cpu,
              '--tempdir', '@PRIVATE_DIR@',
              '--deffile', '@OUTPUT@',
              '@INPUT@'],
    input: [postgres_lib, common_srv, pgport_srv],
    output: 'postgres.def',
    depends: [postgres_lib, common_srv, pgport_srv],
    install: false,
    build_by_default: false,
  )

  backend_link_args += '/DEF:@0@'.format(postgres_def.full_path())
  backend_link_depends += postgres_def
  # Due to the way msvc and meson's precompiled headers implementation
  # interact, we need to have symbols from the full library available. Could
  # be restricted to b_pch=true.
  backend_link_with += postgres_lib

elif host_system == 'aix'
  # The '.' argument leads mkldexport.sh to emit "#! .", which refers to the
  # main executable, allowing extension libraries to resolve their undefined
  # symbols to symbols in the postgres binary.
  postgres_imp = custom_target('postgres.imp',
    command: [files('port/aix/mkldexport.sh'), '@INPUT@', '.'],
    input: postgres_lib,
    output: 'postgres.imp',
    capture: true,
    install: true,
    install_dir: dir_lib_pkg,
    build_by_default: false,
  )
  # -Wl,-bE:exportfile indicates these symbols are exported by postgres binary
  backend_link_args += '-Wl,-bE:@0@'.format(postgres_imp.full_path())
  backend_link_depends += postgres_imp
  install_data(
	'port/aix/mkldexport.sh',
	install_dir: dir_pgxs / 'src/backend/port/aix')
endif

backend_input = []
backend_objs = [postgres_lib.extract_all_objects(recursive: false)]

# As of 1/2010:
# The probes.o file is necessary for dtrace support on Solaris, and on recent
# versions of systemtap.  (Older systemtap releases just produce an empty
# file, but that's okay.)  However, macOS's dtrace doesn't use it and doesn't
# even recognize the -G option.  So, build probes.o except on macOS.
# This might need adjustment as other platforms add dtrace support.
#
# On at least linux we don't actually need to pass in all the objects, but
# at least on FreeBSD and Solaris we have to.
#
# XXX: The reason we don't use the objects for generated sources is that doing
# so is not supported in older meson versions. Luckily we don't have probes in
# generated sources...
if dtrace.found() and host_system != 'darwin'
  backend_input += custom_target(
    'probes.o',
    input: ['utils/probes.d', postgres_lib.extract_objects(backend_sources, timezone_sources)],
    output: 'probes.o',
    command: [dtrace, '-C', '-G', '-o', '@OUTPUT@', '-s', '@INPUT@'],
    install: false,
  )
endif

if host_system == 'windows'
  post_export_backend_sources += rc_bin_gen.process(win32ver_rc, extra_args: [
    '--NAME', 'postgres',
    '--FILEDESC', 'PostgreSQL Server',])
endif

# YB
backend_link_args += yb_backend_link_args + yb_exe_link_args + yb_exe_ldflags_ex

postgres = executable('postgres',
  backend_input,
  sources: post_export_backend_sources,
  objects: backend_objs,
  link_args: backend_link_args,
  link_with: backend_link_with,
  link_depends: backend_link_depends,
  export_dynamic: true,
  implib: 'postgres',
  dependencies: backend_build_deps,
  kwargs: default_bin_args,
)

backend_targets += postgres

# YB: libyb_pgbackend, the backend objects as a shared library for DocDB, which
# calls the ybgate API.  It exports only the symbols in exports-common.txt (and
# exports-test.txt for test builds).  Those files list bare symbol names, which
# gen_export.pl does not take.  No backslashes in the perl code: meson turns
# them into slashes in command arguments.
yb_pgbackend_exports = custom_target('yb_pgbackend.exports',
  input: get_option('yb_build_tests') ?
    files('exports-common.txt', 'exports-test.txt') :
    files('exports-common.txt'),
  output: 'yb_pgbackend_exports.list',
  command: [perl, '-ne',
    host_system == 'darwin' ?
      'print "_$1", chr(10) if /^([^#[:space:]][^[:space:]]*)/' :
      'BEGIN { print "{ global:", chr(10) } print "$1;", chr(10) if /^([^#[:space:]][^[:space:]]*)/; END { print " local: *;", chr(10), "};", chr(10) }',
    '@INPUT@'],
  capture: true,
)

yb_pgbackend = shared_library('yb_pgbackend',
  objects: backend_objs,
  link_with: backend_link_with,
  link_args: [export_fmt.format(yb_pgbackend_exports.full_path())]
    + yb_backend_link_args,
  link_depends: yb_pgbackend_exports,
  version: '1.' + pg_version_major.to_string(),
  soversion: '1',
  darwin_versions: ['1', '1.' + pg_version_major.to_string()],
  dependencies: backend_build_deps + [shlib_code],
  kwargs: default_lib_args + {'name_prefix': 'lib'},
)
backend_targets += yb_pgbackend

# The make build also installs a static library and a .pc file.  Nothing in
# the repo uses either.
yb_pgbackend_st = static_library('yb_pgbackend',
  objects: backend_objs,
  link_whole: backend_link_with,
  kwargs: default_lib_args + {'name_prefix': 'lib'},
)
backend_targets += yb_pgbackend_st

pkgconfig.generate(
  name: 'libyb_pgbackend',
  description: 'PostgreSQL libyb_pgbackend library',
  url: pg_url,
  libraries: yb_pgbackend,
  libraries_private: backend_both_deps + yb_backend_link_args,
)

pg_mod_c_args = cflags_mod
pg_mod_cxx_args = cxxflags_mod
pg_mod_link_args = ldflags_sl + ldflags_mod
pg_mod_link_depend = []

# A few platforms like MacOS and Windows link shared modules against postgres,
# or a [import] library derived from it. Set up the link flags for that.
if mod_link_args_fmt.length() > 0
  # To avoid unnecessary build-time dependencies on other operating systems,
  # only add the dependency when necessary.
  pg_mod_link_depend += postgres

  name = mod_link_with_name.format('postgres')
  link_with_uninst = meson.current_build_dir() / name
  link_with_inst = '${@0@}/@1@'.format(mod_link_with_dir, name)

  foreach el : mod_link_args_fmt
    pg_mod_link_args += el.format(link_with_uninst)
  endforeach
endif


# Note there's intentionally no dependency on pgport/common here - we want the
# symbols from the main binary for extension modules, rather than the
# extension linking separately to pgport/common.
backend_mod_code = declare_dependency(
  compile_args: pg_mod_c_args,
  include_directories: postgres_inc,
  link_args: pg_mod_link_args,
  sources: generated_backend_headers_stamp,
  dependencies: backend_mod_deps,
)

# normal extension modules
pg_mod_args = default_mod_args + {
  'dependencies': [backend_mod_code],
  'cpp_args': pg_mod_cxx_args,
  'link_depends': pg_mod_link_depend,
}

# extension modules that shouldn't be installed by default, as they're only
# for testing
pg_test_mod_args = pg_mod_args + {
  'install': false
}

# YB: test-only modules are built for meson's own test suites only, as YB
# builds none of them with make (a few do not build with YB's -Werror flags).
# The ones YB's tests load are installed explicitly.
pg_test_mod_args += {
  'build_by_default': false,
}



# Shared modules that, on some system, link against the server binary. Only
# enter these after we defined the server build.

subdir('jit/llvm')
subdir('replication/libpqwalreceiver')
subdir('replication/pgoutput')
subdir('replication/pgrepack')
subdir('snowball')
subdir('utils/mb/conversion_procs')
