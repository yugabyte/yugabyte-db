set(kw_library kiwi)
set(kw_src md5.c options.c)

add_library(kw_library_static STATIC ${kw_src})
set_target_properties(kw_library_static PROPERTIES OUTPUT_NAME ${kw_library})

# YB: e.g. YugabyteDB's version of Postgres has to be built before Odyssey.
if(NOT "${OD_EXTRA_DEPENDENCIES}" STREQUAL "")
    add_dependencies(kw_library_static ${OD_EXTRA_DEPENDENCIES})
endif()
