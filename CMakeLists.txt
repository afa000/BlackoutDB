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

add_library(blackout src/posix_file.cpp)
target_include_directories(blackout PUBLIC src)

enable_testing()
find_package(GTest REQUIRED)
include(GoogleTest)

add_executable(blackout_tests tests/posix_file_test.cpp)
target_link_libraries(blackout_tests PRIVATE blackout GTest::gtest_main)
gtest_discover_tests(blackout_tests)
