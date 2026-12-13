add_library(mda_core STATIC
  core/version.cpp
)
target_include_directories(mda_core PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(mda_core PUBLIC Threads::Threads PRIVATE mda_warnings)
target_compile_definitions(mda_core PUBLIC
  $<$<BOOL:${MDA_HAVE_FLOAT_FROM_CHARS}>:MDA_HAVE_FLOAT_FROM_CHARS=1>)
target_compile_definitions(mda_core PRIVATE MDA_VERSION="${PROJECT_VERSION}")
