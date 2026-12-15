include(FetchContent)
FetchContent_Declare(
  googletest
  URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
  URL_HASH SHA256=7b42b4d6ed48810c5362c265a17faebe90dc2373c885e5216439d37927f02926
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

include(GoogleTest)

add_executable(mda_tests
  unit/smoke_test.cpp
  unit/core/aggregator_core_test.cpp
  unit/core/book_log_test.cpp
  unit/core/cli_test.cpp
  unit/core/parser_test.cpp
  unit/core/pending_publish_queue_test.cpp
  unit/core/protocol_test.cpp
  unit/core/quote_book_test.cpp
  unit/core/validation_test.cpp
  unit/queue/bounded_mpsc_queue_test.cpp
  unit/queue/spsc_ring_test.cpp
  unit/engine/aggregator_test.cpp
  unit/engine/application_test.cpp
  unit/engine/feed_handler_test.cpp
  unit/engine/publisher_test.cpp
  unit/net/tcp_test.cpp
  unit/sim/quote_generator_test.cpp
)
# Shared test helpers (thread_helpers.hpp, test_client.hpp) live in tests/unit.
target_include_directories(mda_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/unit)
target_link_libraries(mda_tests PRIVATE mda_core mda_queue mda_sim mda_net mda_engine mda_warnings GTest::gtest_main)
gtest_discover_tests(mda_tests DISCOVERY_MODE PRE_TEST)

# Process tests (requirements §6.6.4): run the built mda_aggregator binary and signal it.
add_executable(mda_e2e_tests e2e/process_test.cpp)
target_include_directories(mda_e2e_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/unit)
target_compile_definitions(mda_e2e_tests PRIVATE MDA_AGGREGATOR_PATH="$<TARGET_FILE:mda_aggregator>")
target_link_libraries(mda_e2e_tests PRIVATE mda_net mda_warnings GTest::gtest_main)
add_dependencies(mda_e2e_tests mda_aggregator)
gtest_discover_tests(mda_e2e_tests DISCOVERY_MODE PRE_TEST)
