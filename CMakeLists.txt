cmake_minimum_required(VERSION 3.20)
project(orderbook VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(OB_BUILD_TESTS "Build unit tests" ON)
option(OB_SANITIZE "Build with AddressSanitizer + UBSan" OFF)
option(OB_TSAN "Build with ThreadSanitizer (not together with OB_SANITIZE)" OFF)

add_compile_options(-Wall -Wextra -Wpedantic -Wshadow -Wconversion)
if(OB_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()
if(OB_TSAN)
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
  add_link_options(-fsanitize=thread)
endif()

# Core library: everything except main() lives here so tests and apps share it.
add_library(orderbook src/order_book.cpp)
target_include_directories(orderbook PUBLIC include)

# ITCH 5.0 decoder + streaming reader. The .gz file is inflated incrementally.
# Inflate library for .gz input. OB_INFLATE=auto uses zlib-ng (about 27% faster gunzip on the
# 2019-12-30 file, see docs/design.md) when it is installed, else zlib; zlib-ng and zlib force
# one. zlib-ng is used through its native zng_ API, so both can be installed side by side.
set(OB_INFLATE "auto" CACHE STRING "Inflate library: auto, zlib or zlib-ng")
set_property(CACHE OB_INFLATE PROPERTY STRINGS auto zlib zlib-ng)
set(OB_INFLATE_USE_ZLIB_NG OFF)
if(NOT OB_INFLATE STREQUAL "zlib")
  find_path(ZLIBNG_INCLUDE_DIR zlib-ng.h)
  find_library(ZLIBNG_LIBRARY NAMES z-ng zlib-ng)
  if(ZLIBNG_INCLUDE_DIR AND ZLIBNG_LIBRARY)
    set(OB_INFLATE_USE_ZLIB_NG ON)
  elseif(OB_INFLATE STREQUAL "zlib-ng")
    message(FATAL_ERROR "OB_INFLATE=zlib-ng but zlib-ng.h / libz-ng were not found "
                        "(brew install zlib-ng, or set CMAKE_PREFIX_PATH)")
  endif()
endif()
find_package(ZLIB REQUIRED)  # always: the decoder tests write .gz fixtures with zlib
if(OB_INFLATE_USE_ZLIB_NG)
  message(STATUS "orderbook: inflate library zlib-ng (${ZLIBNG_LIBRARY})")
else()
  message(STATUS "orderbook: inflate library zlib")
endif()
find_package(Threads REQUIRED)
add_library(itch src/itch.cpp src/itch_stream.cpp src/itch_stats.cpp src/symbol_directory.cpp
            src/replay_timing.cpp src/threaded_source.cpp)
target_include_directories(itch PUBLIC include)
target_link_libraries(itch PUBLIC Threads::Threads)
if(OB_INFLATE_USE_ZLIB_NG)
  target_include_directories(itch PRIVATE ${ZLIBNG_INCLUDE_DIR})
  target_compile_definitions(itch PRIVATE OB_USE_ZLIB_NG WITH_GZFILEOP)
  target_link_libraries(itch PUBLIC ${ZLIBNG_LIBRARY})
else()
  target_link_libraries(itch PUBLIC ZLIB::ZLIB)
endif()

# Stage 2 pipeline: Stock Filter + Replay Engine (the ITCH -> OrderBook adapter) + driver.
# Layering: orderbook (core) depends on nothing; itch (reader, parser, symbol directory) does
# not know the book; only itch_replay links the two.
add_library(itch_replay src/replay_engine.cpp src/stock_filter.cpp src/itch_replay.cpp
            src/book_snapshot.cpp)
target_link_libraries(itch_replay PUBLIC itch orderbook)

add_executable(ob_itch_replay apps/itch_replay.cpp)
target_link_libraries(ob_itch_replay PRIVATE itch_replay)

# Symbol -> stock locate listing for one trading day's file.
add_executable(ob_itch_directory apps/itch_directory.cpp)
target_link_libraries(ob_itch_directory PRIVATE itch_replay)

# In-memory replay benchmark (Stage 3): loads N frames once, then times replay() over them.
# Build with -DCMAKE_BUILD_TYPE=Release for meaningful numbers.
add_executable(ob_replay_bench apps/replay_bench.cpp)
target_link_libraries(ob_replay_bench PRIVATE itch_replay)

add_executable(ob_itch_stats apps/itch_stats.cpp)
target_link_libraries(ob_itch_stats PRIVATE itch)

add_executable(ob_demo apps/demo.cpp)
target_link_libraries(ob_demo PRIVATE orderbook)

# Synthetic benchmark. Build with -DCMAKE_BUILD_TYPE=Release for meaningful numbers.
add_executable(ob_benchmark apps/benchmark.cpp)
target_link_libraries(ob_benchmark PRIVATE orderbook)

if(OB_BUILD_TESTS)
  include(FetchContent)
  FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG v1.15.2
    GIT_SHALLOW TRUE)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)

  enable_testing()
  add_executable(ob_tests tests/order_book_test.cpp tests/order_pool_test.cpp)
  target_link_libraries(ob_tests PRIVATE orderbook GTest::gtest_main)
  include(GoogleTest)
  gtest_discover_tests(ob_tests)

  # Decoder tests use small hand-built binary fixtures; the real ITCH file is never needed.
  add_executable(itch_tests tests/itch_test.cpp)
  target_link_libraries(itch_tests PRIVATE itch ZLIB::ZLIB GTest::gtest_main)
  gtest_discover_tests(itch_tests)

  add_executable(itch_replay_tests tests/itch_replay_test.cpp tests/symbol_directory_test.cpp
                                 tests/stock_filter_test.cpp
                                 tests/book_snapshot_test.cpp tests/replay_scenarios_test.cpp
                                 tests/replay_timing_test.cpp tests/threaded_source_test.cpp)
  target_link_libraries(itch_replay_tests PRIVATE itch_replay GTest::gtest_main)
  gtest_discover_tests(itch_replay_tests)

  # Real market-data test: replays a whole AAPL day from the Nasdaq sample file. Always built;
  # every test SKIPS when the file is missing. Registered with ctest only with
  # -DOB_DATA_TESTS=ON (it takes a minute or two), under the label "data".
  add_executable(itch_data_tests tests/itch_data_test.cpp)
  target_link_libraries(itch_data_tests PRIVATE itch_replay GTest::gtest_main)
  target_compile_definitions(itch_data_tests PRIVATE
    OB_DEFAULT_ITCH_DATA="${CMAKE_SOURCE_DIR}/data/12302019.NASDAQ_ITCH50.gz")
  option(OB_DATA_TESTS "Register the real ITCH data test with ctest" OFF)
  set(OB_ITCH_DATA "${CMAKE_SOURCE_DIR}/data/12302019.NASDAQ_ITCH50.gz"
      CACHE FILEPATH "ITCH 5.0 file for the data test")
  if(OB_DATA_TESTS)
    add_test(NAME itch_data_aapl COMMAND itch_data_tests)
    set_tests_properties(itch_data_aapl PROPERTIES
      LABELS data TIMEOUT 1800 ENVIRONMENT "ITCH_DATA_FILE=${OB_ITCH_DATA}")
  endif()

  # Small, fast run so CI (including the sanitizer job) checks that the benchmark's replay
  # matches its generator. This is a correctness smoke test, not a performance measurement.
  add_test(NAME benchmark_smoke COMMAND ob_benchmark --orders 20000 --seed 7 --sample-every 3)

  # Synthetic ITCH day (Stage 3, step 6): a deterministic generator built from the test
  # fixtures, for the replay benchmark and the CI performance guard. No market data needed.
  add_executable(ob_itch_synth tests/itch_synth.cpp)
  target_include_directories(ob_itch_synth PRIVATE tests)

  # Allocation guard: once the books reach their working size, replaying more messages must
  # not allocate. Deterministic, so it runs in every build type, sanitizers included.
  add_test(NAME replay_synth_data
           COMMAND ob_itch_synth ${CMAKE_BINARY_DIR}/synth_small.itch
                   --frames 200000 --stocks 50 --max-live 64 --seed 7)
  set_tests_properties(replay_synth_data PROPERTIES FIXTURES_SETUP synth_small)
  add_test(NAME replay_alloc_guard_ticker
           COMMAND ob_replay_bench ${CMAKE_BINARY_DIR}/synth_small.itch --ticker SYN0
                   --runs 1 --max-late-allocs 0)
  add_test(NAME replay_alloc_guard_all_symbols
           COMMAND ob_replay_bench ${CMAKE_BINARY_DIR}/synth_small.itch --all-symbols
                   --runs 1 --max-late-allocs 0)
  set_tests_properties(replay_alloc_guard_ticker replay_alloc_guard_all_symbols
                       PROPERTIES FIXTURES_REQUIRED synth_small)
endif()
