cmake_minimum_required(VERSION 3.25)  # FetchContent_Declare(... SYSTEM)

project(lsm_tree LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Linked PRIVATE by our own targets only, so third-party code is unaffected.
add_library(lsm_warnings INTERFACE)
target_compile_options(lsm_warnings INTERFACE
  -Wall
  -Wextra
  -Wpedantic
  -Werror
  -Wshadow
  -Wnon-virtual-dtor
)

include(CTest)
include(FetchContent)
FetchContent_Declare(
  googletest
  GIT_REPOSITORY https://github.com/google/googletest.git
  GIT_TAG v1.14.0
  GIT_SHALLOW ON
  SYSTEM
)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)
include(GoogleTest)

add_library(lsm_core STATIC
  src/arena.cpp
  src/bloom_filter.cpp
  src/coding.cpp
  src/compaction.cpp
  src/crc32c.cpp
  src/db.cpp
  src/db_iterator.cpp
  src/file_util.cpp
  src/filename.cpp
  src/internal_key.cpp
  src/log_record.cpp
  src/manifest.cpp
  src/memtable.cpp
  src/merging_iterator.cpp
  src/sstable_builder.cpp
  src/sstable_format.cpp
  src/sstable_reader.cpp
  src/status.cpp
  src/wal.cpp
)
target_include_directories(lsm_core PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(lsm_core PRIVATE lsm_warnings)

add_library(lsm_cli_commands STATIC
  src/cli.cpp
)
target_link_libraries(lsm_cli_commands PUBLIC lsm_core PRIVATE lsm_warnings)

add_executable(lsm_cli
  src/cli_main.cpp
)
target_link_libraries(lsm_cli PRIVATE lsm_cli_commands lsm_warnings)

add_executable(lsm_bench
  src/bench_main.cpp
)
target_link_libraries(lsm_bench PRIVATE lsm_core lsm_warnings)

add_executable(lsm_tests
  tests/bloom_filter_test.cpp
  tests/cli_test.cpp
  tests/coding_test.cpp
  tests/compaction_test.cpp
  tests/crc32c_test.cpp
  tests/db_iterator_test.cpp
  tests/db_test.cpp
  tests/internal_key_test.cpp
  tests/manifest_test.cpp
  tests/memtable_test.cpp
  tests/merging_iterator_test.cpp
  tests/oracle_fuzz_test.cpp
  tests/sanity_test.cpp
  tests/skiplist_test.cpp
  tests/sstable_format_test.cpp
  tests/sstable_test.cpp
  tests/wal_test.cpp
)
target_link_libraries(lsm_tests PRIVATE
  lsm_cli_commands lsm_core lsm_warnings GTest::gtest_main)
target_compile_definitions(lsm_tests PRIVATE
  LSM_CLI_PATH="$<TARGET_FILE:lsm_cli>")
add_dependencies(lsm_tests lsm_cli)
gtest_discover_tests(lsm_tests)

# Checks that the benchmarks run, not how fast.
add_test(NAME lsm_bench_smoke COMMAND lsm_bench --scale=0.01)
