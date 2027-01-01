
# - Try to find the PostgreSQL libraries
#
#  YB_OD_PG_CONFIG        - pg_config of the PostgreSQL to use
#
#  POSTGRESQL_INCLUDE_DIR - PostgreSQL server include directory
#  POSTGRESQL_LIBRARY     - PostgreSQL library
#  POSTGRESQL_LIBPGPORT   - PostgreSQL port library
#  YB_OD_PQ_INCLUDE_DIR   - PostgreSQL PQ include directory
#  PQ_LIBRARY             - PostgreSQL PQ library
#  PG_VERSION_NUM         - PostgreSQL version
#
# YB: Everything comes from the one pg_config, so that headers and libraries of
# different installs cannot be mixed. The results are not cached: a second
# configure would skip this module because POSTGRESQL_LIBRARY is set, and with
# another YB_OD_PG_CONFIG it would use the old install.

include(FindPackageHandleStandardArgs)

# Creating a cache entry drops a normal variable of the same name (CMP0126), which
# is how an embedding project may have set it.
if(NOT DEFINED YB_OD_PG_CONFIG)
    set(YB_OD_PG_CONFIG "pg_config" CACHE STRING "pg_config of the PostgreSQL to build against")
endif()

function(yb_od_pg_config option out_var)
    execute_process (
        COMMAND "${YB_OD_PG_CONFIG}" "${option}"
        OUTPUT_VARIABLE value
        RESULT_VARIABLE result
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    if(NOT "${result}" STREQUAL "0")
        message(FATAL_ERROR "'${YB_OD_PG_CONFIG} ${option}' failed: ${result}. Set YB_OD_PG_CONFIG to the path of pg_config.")
    endif()
    set(${out_var} "${value}" PARENT_SCOPE)
endfunction()

yb_od_pg_config(--version PG_VERSION_NUM)
yb_od_pg_config(--includedir YB_OD_PQ_INCLUDE_DIR)
yb_od_pg_config(--includedir-server POSTGRESQL_INCLUDE_DIR)
yb_od_pg_config(--libdir PG_LIBDIR)
yb_od_pg_config(--pkglibdir PG_PKGLIBDIR)

# Some distributions package the static libraries in pkglibdir.
foreach(yb_dir "${PG_PKGLIBDIR}" "${PG_LIBDIR}")
    if(EXISTS "${yb_dir}/libpgcommon.a")
        set(POSTGRESQL_LIBRARY "${yb_dir}/libpgcommon.a")
        set(POSTGRESQL_LIBPGPORT "${yb_dir}/libpgport.a")
        break()
    endif()
endforeach()

# Not libpq.a, which needs the libraries that this libpq was configured with.
if(EXISTS "${PG_LIBDIR}/libpq${CMAKE_SHARED_LIBRARY_SUFFIX}")
    set(PQ_LIBRARY "${PG_LIBDIR}/libpq${CMAKE_SHARED_LIBRARY_SUFFIX}")
endif()

find_package_handle_standard_args(
    PostgreSQL
    REQUIRED_VARS POSTGRESQL_LIBRARY PQ_LIBRARY POSTGRESQL_INCLUDE_DIR
)
