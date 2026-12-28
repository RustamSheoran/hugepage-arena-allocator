cmake_minimum_required(VERSION 3.20)

project(hugepage_arena_allocator LANGUAGES CXX)

set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(HUGEPAGE_ARENA_BUILD_TESTS "Build test executables" ON)
option(HUGEPAGE_ARENA_BUILD_BENCHMARKS "Build benchmark executables" ON)
option(HUGEPAGE_ARENA_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

set(HUGEPAGE_ARENA_WARNINGS
    -Wall
    -Wextra
    -Wpedantic
    -Wconversion
    -Wsign-conversion
    -Wshadow
)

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
        ${HUGEPAGE_ARENA_WARNINGS}
)

if(HUGEPAGE_ARENA_ENABLE_SANITIZERS)
  set(HUGEPAGE_ARENA_SAN_FLAGS -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_compile_options(hugepage_arena PUBLIC ${HUGEPAGE_ARENA_SAN_FLAGS})
  target_link_options(hugepage_arena PUBLIC ${HUGEPAGE_ARENA_SAN_FLAGS})
endif()

if(HUGEPAGE_ARENA_BUILD_TESTS)
  enable_testing()

  foreach(test_name hugepage_arena monotonic_arena fixed_block_pool integration)
    set(target_name "test_${test_name}")
    add_executable(${target_name} "tests/${target_name}.cpp")
    target_link_libraries(${target_name} PRIVATE hugepage_arena::hugepage_arena)
    target_compile_options(${target_name} PRIVATE ${HUGEPAGE_ARENA_WARNINGS})
    add_test(NAME ${test_name} COMMAND ${target_name})
  endforeach()
endif()

if(HUGEPAGE_ARENA_BUILD_BENCHMARKS)
  add_executable(benchmark_allocations benchmarks/benchmark_allocations.cpp)
  target_link_libraries(benchmark_allocations PRIVATE hugepage_arena::hugepage_arena)
  target_compile_options(benchmark_allocations PRIVATE ${HUGEPAGE_ARENA_WARNINGS})

  add_executable(benchmark_tlb benchmarks/benchmark_tlb.cpp)
  target_link_libraries(benchmark_tlb PRIVATE hugepage_arena::hugepage_arena)
  target_compile_options(benchmark_tlb PRIVATE ${HUGEPAGE_ARENA_WARNINGS})
endif()
