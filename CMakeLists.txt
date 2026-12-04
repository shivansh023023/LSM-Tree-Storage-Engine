cmake_minimum_required(VERSION 3.25)  # FetchContent_Declare(... SYSTEM)

project(lsm_tree LANGUAGES CXX)

# Projects that embed this one get only the library.
if(PROJECT_IS_TOP_LEVEL)
  include(CTest)  # Defines BUILD_TESTING, on by default.
endif()
option(LSM_BUILD_TOOLS "Build lsm_cli and lsm_bench" ${PROJECT_IS_TOP_LEVEL})
option(LSM_WARNINGS_AS_ERRORS "Build with -Werror" ${PROJECT_IS_TOP_LEVEL})

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(Threads REQUIRED)

# Linked PRIVATE by our own targets only, so other code is unaffected.
add_library(lsm_warnings INTERFACE)
target_compile_options(lsm_warnings INTERFACE
  -Wall
  -Wextra
  -Wpedantic
  $<$<BOOL:${LSM_WARNINGS_AS_ERRORS}>:-Werror>
  -Wshadow
  -Wnon-virtual-dtor
)

add_library(lsm_core STATIC
  src/arena.cpp
  src/block_cache.cpp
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
add_library(lsm::core ALIAS lsm_core)
target_compile_features(lsm_core PUBLIC cxx_std_20)
target_include_directories(lsm_core PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(lsm_core PUBLIC Threads::Threads PRIVATE lsm_warnings)

if(LSM_BUILD_TOOLS)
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
endif()

if(PROJECT_IS_TOP_LEVEL AND BUILD_TESTING)
  if(NOT LSM_BUILD_TOOLS)
    message(FATAL_ERROR "The tests need LSM_BUILD_TOOLS=ON")
  endif()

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

  add_executable(lsm_tests
    tests/block_cache_test.cpp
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
  # A deadlock fails its test rather than stopping the run.
  gtest_discover_tests(lsm_tests PROPERTIES TIMEOUT 300)

  # Checks that the benchmarks run, not how fast.
  add_test(NAME lsm_bench_smoke COMMAND lsm_bench --scale=0.01)
endif()
