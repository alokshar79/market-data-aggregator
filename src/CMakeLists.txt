add_library(mda_core STATIC
  core/book_log.cpp
  core/cli.cpp
  core/parser.cpp
  core/pending_publish_queue.cpp
  core/protocol.cpp
  core/quote_book.cpp
  core/stats.cpp
  core/validation.cpp
  core/version.cpp
)
target_include_directories(mda_core PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(mda_core PUBLIC Threads::Threads PRIVATE mda_warnings)
target_compile_definitions(mda_core PRIVATE MDA_VERSION="${PROJECT_VERSION}")

# Header-only queues (requirements §6.2): no I/O, no domain knowledge, independent of mda_core.
add_library(mda_queue INTERFACE)
target_include_directories(mda_queue INTERFACE ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(mda_queue INTERFACE Threads::Threads)

# Simulated sources (requirements §6.4.1): synthetic feed lines. No I/O, no threads.
add_library(mda_sim STATIC
  sim/quote_generator.cpp
)
target_link_libraries(mda_sim PUBLIC mda_core PRIVATE mda_warnings)

# Thin POSIX TCP helpers and the RAII Fd (requirements §6.5.2). No dependency on the domain.
add_library(mda_net STATIC
  net/tcp.cpp
)
target_include_directories(mda_net PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(mda_net PRIVATE mda_warnings)

# The threads (requirements §4, §6.3 to §6.5): only this area combines threads, queues and the core.
add_library(mda_engine STATIC
  engine/application.cpp
  engine/aggregator.cpp
  engine/feed_handler.cpp
  engine/publisher.cpp
)
target_link_libraries(mda_engine PUBLIC mda_core mda_queue mda_sim mda_net Threads::Threads
                      PRIVATE mda_warnings)
