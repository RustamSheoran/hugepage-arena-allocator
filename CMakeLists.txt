cmake_minimum_required(VERSION 3.20)

project(hugepage_arena_allocator LANGUAGES CXX)

set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_library(hugepage_arena STATIC
    src/hugepage_arena.cpp
)
add_library(hugepage_arena::hugepage_arena ALIAS hugepage_arena)

target_include_directories(hugepage_arena
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_features(hugepage_arena
    PUBLIC
        cxx_std_20
)

target_compile_options(hugepage_arena
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Wconversion
        -Wshadow
)

option(HUGEPAGE_ARENA_BUILD_TESTS "Build test executables" ON)

if(HUGEPAGE_ARENA_BUILD_TESTS)
  enable_testing()
  add_executable(test_hugepage_arena tests/test_hugepage_arena.cpp)
  target_link_libraries(test_hugepage_arena PRIVATE hugepage_arena::hugepage_arena)
  target_compile_options(test_hugepage_arena PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
  add_test(NAME hugepage_arena COMMAND test_hugepage_arena)

  add_executable(test_monotonic_arena tests/test_monotonic_arena.cpp)
  target_link_libraries(test_monotonic_arena PRIVATE hugepage_arena::hugepage_arena)
  target_compile_options(test_monotonic_arena PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow)
  add_test(NAME monotonic_arena COMMAND test_monotonic_arena)

  add_executable(test_fixed_block_pool tests/test_fixed_block_pool.cpp)
  target_link_libraries(test_fixed_block_pool PRIVATE hugepage_arena::hugepage_arena)
  target_compile_options(test_fixed_block_pool PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow)
  add_test(NAME fixed_block_pool COMMAND test_fixed_block_pool)

  add_executable(test_integration tests/test_integration.cpp)
  target_link_libraries(test_integration PRIVATE hugepage_arena::hugepage_arena)
  target_compile_options(test_integration PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow)
  add_test(NAME integration COMMAND test_integration)
endif()
