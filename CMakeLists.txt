cmake_minimum_required(VERSION 3.20)
project(mdfeed VERSION 0.1.0 DESCRIPTION "Market data feed handler and L2 order book" LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)           # -std=c++20, not -std=gnu++20
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)   # compile_commands.json for clangd

option(MDFEED_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(MDFEED_WERROR "Treat compiler warnings as errors" OFF)
option(MDFEED_BUILD_TESTS "Build the unit tests (downloads GoogleTest)" ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Sanitizers apply to everything (also GoogleTest), so they are set before any target.
if(MDFEED_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
  add_link_options(-fsanitize=address,undefined)
endif()

# Warnings only for our own code, through an "interface" target that carries flags, no files.
add_library(mdfeed_warnings INTERFACE)
target_compile_options(mdfeed_warnings INTERFACE
  -Wall -Wextra -Wpedantic -Wshadow
  $<$<BOOL:${MDFEED_WERROR}>:-Werror>)

add_library(mdfeed
  src/message.cpp
  src/order_book.cpp
  src/feed_handler.cpp
  src/net.cpp
  src/day_file.cpp)
target_include_directories(mdfeed PUBLIC include)
target_compile_features(mdfeed PUBLIC cxx_std_20)
target_link_libraries(mdfeed PRIVATE mdfeed_warnings)

# Opt-in allocation counting (replaces the global operator new): benchmark and tests only.
add_library(mdfeed_alloc_counter OBJECT src/alloc_counter.cpp)
target_include_directories(mdfeed_alloc_counter PUBLIC include)
target_link_libraries(mdfeed_alloc_counter PRIVATE mdfeed_warnings)

foreach(app IN ITEMS publisher snapshot_server handler replay_bench)
  add_executable(${app} apps/${app}.cpp)
  target_link_libraries(${app} PRIVATE mdfeed mdfeed_warnings)
endforeach()
target_link_libraries(replay_bench PRIVATE mdfeed_alloc_counter)

if(MDFEED_BUILD_TESTS)
  include(FetchContent)
  FetchContent_Declare(googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.17.0.tar.gz
    URL_HASH SHA256=65fab701d9829d38cb77c14acdc431d2108bfdbf8979e40eb8ae567edf10b27c
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)

  enable_testing()
  add_executable(mdfeed_tests
    tests/test_message.cpp
    tests/test_order_book.cpp
    tests/test_feed_handler.cpp)
  target_link_libraries(mdfeed_tests PRIVATE mdfeed mdfeed_alloc_counter mdfeed_warnings GTest::gtest_main)
  include(GoogleTest)
  gtest_discover_tests(mdfeed_tests DISCOVERY_MODE PRE_TEST)
endif()
