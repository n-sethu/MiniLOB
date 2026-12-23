cmake_minimum_required(VERSION 3.24)
project(minilob LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(MINILOB_BUILD_TESTS "Build the test suite" ${PROJECT_IS_TOP_LEVEL})
option(MINILOB_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(MINILOB_WERROR "Treat warnings as errors" OFF)

find_package(ZLIB REQUIRED)

add_library(minilob_warnings INTERFACE)
target_compile_options(minilob_warnings INTERFACE -Wall -Wextra -Wpedantic -Wshadow
                                                  $<$<BOOL:${MINILOB_WERROR}>:-Werror>)

if(MINILOB_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all
                      -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

add_library(minilob src/order_book.cpp src/itch_reader.cpp src/replay.cpp)
target_include_directories(minilob PUBLIC include)
target_link_libraries(minilob PUBLIC ZLIB::ZLIB PRIVATE minilob_warnings)

add_executable(lob_replay apps/lob_replay.cpp)
target_link_libraries(lob_replay PRIVATE minilob minilob_warnings)

add_executable(lob_features apps/lob_features.cpp)
target_link_libraries(lob_features PRIVATE minilob minilob_warnings)

add_executable(lob_bench bench/bench_book.cpp)
target_link_libraries(lob_bench PRIVATE minilob minilob_warnings)

# Legacy converter for the crypto snapshot CSV, kept for the old experiments.
add_executable(crypto_metrics tools/crypto_metrics.cpp)

if(MINILOB_BUILD_TESTS)
  include(FetchContent)
  FetchContent_Declare(
    googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
    URL_HASH SHA256=7b42b4d6ed48810c5362c265a17faebe90dc2373c885e5216439d37927f02926
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    FIND_PACKAGE_ARGS NAMES GTest)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)

  enable_testing()
  include(GoogleTest)
  add_executable(minilob_tests tests/test_order_book.cpp tests/test_differential.cpp
                               tests/test_itch.cpp)
  target_link_libraries(minilob_tests PRIVATE minilob minilob_warnings GTest::gtest_main)
  target_compile_definitions(minilob_tests
                             PRIVATE MINILOB_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
  gtest_discover_tests(minilob_tests DISCOVERY_TIMEOUT 60 PROPERTIES TIMEOUT 1800)

  # End-to-end: the CLI replays the synthetic day and reports it clean.
  add_test(NAME lob_replay_synthetic
           COMMAND lob_replay ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/synthetic.itch --strict)
  set_tests_properties(lob_replay_synthetic PROPERTIES PASS_REGULAR_EXPRESSION "result +CLEAN")
endif()
