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

add_compile_options(-Wall -Wextra -Wpedantic -Wshadow -Wconversion)
if(OB_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

# Core library: everything except main() lives here so tests and apps share it.
add_library(orderbook src/order_book.cpp)
target_include_directories(orderbook PUBLIC include)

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
  add_executable(ob_tests tests/order_book_test.cpp)
  target_link_libraries(ob_tests PRIVATE orderbook GTest::gtest_main)
  include(GoogleTest)
  gtest_discover_tests(ob_tests)

  # Small, fast run so CI (including the sanitizer job) checks that the benchmark's replay
  # matches its generator. This is a correctness smoke test, not a performance measurement.
  add_test(NAME benchmark_smoke COMMAND ob_benchmark --orders 20000 --seed 7 --sample-every 3)
endif()
