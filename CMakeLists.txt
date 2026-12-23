cmake_minimum_required(VERSION 3.28)
project(BlackoutDB LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(BLACKOUT_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

add_compile_options(-Wall -Wextra -Wpedantic -Wconversion -Wshadow)

if(BLACKOUT_SANITIZE)
  # Abort on the first problem so a test cannot pass after undefined behavior.
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

add_library(blackout
  src/crc32c.cpp
  src/log.cpp
  src/posix_file.cpp
  src/store.cpp
)
target_include_directories(blackout PUBLIC src)

enable_testing()
find_package(GTest REQUIRED)
include(GoogleTest)

add_executable(blackout_tests
  tests/crc32c_test.cpp
  tests/log_test.cpp
  tests/posix_file_test.cpp
  tests/store_test.cpp
)
target_link_libraries(blackout_tests PRIVATE blackout GTest::gtest_main)
gtest_discover_tests(blackout_tests)
