cmake_minimum_required(VERSION 3.28)
project(BlackoutDB LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(BLACKOUT_SANITIZE "" CACHE STRING "Sanitizers to build with, such as address,undefined or thread")

add_compile_options(-Wall -Wextra -Wpedantic -Wconversion -Wshadow)

if(BLACKOUT_SANITIZE)
  # Abort on the first problem so a test cannot pass after undefined behavior. Light optimization
  # makes the tests several times faster and keeps the checks.
  add_compile_options(-O1 -fsanitize=${BLACKOUT_SANITIZE} -fno-sanitize-recover=all -fno-omit-frame-pointer)
  add_link_options(-fsanitize=${BLACKOUT_SANITIZE})
endif()

add_library(blackout
  src/btree.cpp
  src/buffer_pool.cpp
  src/crc32c.cpp
  src/log.cpp
  src/node.cpp
  src/page_file.cpp
  src/posix_file.cpp
  src/store.cpp
)
target_include_directories(blackout PUBLIC src)
find_package(Threads REQUIRED)
target_link_libraries(blackout PUBLIC Threads::Threads)

add_library(blackout_simulation
  sim/crash_search.cpp
  sim/sim_disk.cpp
)
target_include_directories(blackout_simulation PUBLIC sim)
target_link_libraries(blackout_simulation PUBLIC blackout)

add_executable(blackout_sim tools/blackout_sim.cpp)
target_link_libraries(blackout_sim PRIVATE blackout_simulation)

add_executable(blackout_bench tools/blackout_bench.cpp)
target_link_libraries(blackout_bench PRIVATE blackout)

enable_testing()
find_package(GTest REQUIRED)
include(GoogleTest)

add_executable(blackout_tests
  tests/btree_test.cpp
  tests/buffer_pool_test.cpp
  tests/concurrency_test.cpp
  tests/crash_search_test.cpp
  tests/crc32c_test.cpp
  tests/log_test.cpp
  tests/node_test.cpp
  tests/page_file_test.cpp
  tests/posix_file_test.cpp
  tests/sim_disk_test.cpp
  tests/store_test.cpp
)
target_link_libraries(blackout_tests PRIVATE blackout_simulation GTest::gtest_main)
gtest_discover_tests(blackout_tests)
