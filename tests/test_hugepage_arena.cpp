#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <utility>

#include "hugepage_arena/hugepage_arena.hpp"

#define CHECK(expr)                                                           \
  do {                                                                        \
    if (!(expr)) {                                                            \
      std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #expr "\n"; \
      return false;                                                           \
    }                                                                         \
  } while (false)

namespace {

using hugepage_arena::ArenaErrorCode;
using hugepage_arena::DefaultHugePageSize;
using hugepage_arena::FallbackPolicy;
using hugepage_arena::HugePageArena;

bool test_invalid_inputs() {
  auto zero_size = HugePageArena::create({.size_bytes = 0});
  CHECK(!zero_size);
  CHECK(!zero_size.arena);
  CHECK(zero_size.error.code == ArenaErrorCode::InvalidSize);

  auto zero_page = HugePageArena::create({
      .size_bytes = DefaultHugePageSize,
      .huge_page_size = 0,
  });
  CHECK(!zero_page);
  CHECK(zero_page.error.code == ArenaErrorCode::InvalidPageSize);

  auto non_pow2 = HugePageArena::create({
      .size_bytes = 3ULL * 1024ULL * 1024ULL,
      .huge_page_size = 3ULL * 1024ULL * 1024ULL,
  });
  CHECK(!non_pow2);
  CHECK(non_pow2.error.code == ArenaErrorCode::InvalidPageSize);

  auto unaligned_size = HugePageArena::create({
      .size_bytes = DefaultHugePageSize + 1,
      .huge_page_size = DefaultHugePageSize,
  });
  CHECK(!unaligned_size);
  CHECK(unaligned_size.error.code == ArenaErrorCode::InvalidSize);

  auto sub_kib_page = HugePageArena::create({
      .size_bytes = 1024,
      .huge_page_size = 512,
  });
  CHECK(!sub_kib_page);
  CHECK(sub_kib_page.error.code == ArenaErrorCode::UnsupportedHugePageSize);

  auto unsupported_page = HugePageArena::create({
      .size_bytes = 64ULL * 1024ULL,
      .huge_page_size = 64ULL * 1024ULL,
  });
  CHECK(!unsupported_page);
  CHECK(unsupported_page.error.code == ArenaErrorCode::UnsupportedHugePageSize);

  return true;
}

bool test_unsupported_size_fails_even_with_fallback() {
  auto result = HugePageArena::create({
      .size_bytes = 64ULL * 1024ULL,
      .huge_page_size = 64ULL * 1024ULL,
      .fallback = FallbackPolicy::FallbackToRegularPages,
  });
  CHECK(!result);
  CHECK(!result.arena);
  CHECK(result.error.code == ArenaErrorCode::UnsupportedHugePageSize);

  return true;
}

bool test_strict_hugetlb_fails_when_unavailable() {
  auto result = HugePageArena::create({
      .size_bytes = DefaultHugePageSize,
      .huge_page_size = DefaultHugePageSize,
      .fallback = FallbackPolicy::StrictHugeTLB,
  });
  if (result) {
    std::cout << "[SKIP] strict_hugetlb_fails_when_unavailable (huge pages are available)\n";
    return true;
  }

  CHECK(!result.arena);
  CHECK(result.error.code == ArenaErrorCode::MappingFailed);
  CHECK(result.error.sys_errno == ENOMEM);

  return true;
}

bool test_explicit_fallback() {
  auto result = HugePageArena::create({
      .size_bytes = DefaultHugePageSize,
      .huge_page_size = DefaultHugePageSize,
      .fallback = FallbackPolicy::FallbackToRegularPages,
  });
  CHECK(result);
  CHECK(result.arena);

  auto& arena = result.arena;
  const long regular_page = sysconf(_SC_PAGESIZE);
  CHECK(regular_page > 0);

  CHECK(arena.data() != nullptr);
  CHECK(arena.size() == DefaultHugePageSize);
  CHECK(arena.bytes().size() == DefaultHugePageSize);
  CHECK(!arena.is_huge_page());
  CHECK(arena.page_size() == static_cast<std::size_t>(regular_page));

  auto mem = arena.bytes();
  for (std::size_t i = 0; i < mem.size(); i += arena.page_size()) {
    mem[i] = static_cast<std::byte>(i % 251);
  }
  mem.back() = std::byte{0xA5};

  for (std::size_t i = 0; i < mem.size(); i += arena.page_size()) {
    CHECK(mem[i] == static_cast<std::byte>(i % 251));
  }
  CHECK(mem.back() == std::byte{0xA5});

  return true;
}

bool test_base_pointer_alignment() {
  auto result = HugePageArena::create({
      .size_bytes = DefaultHugePageSize,
      .huge_page_size = DefaultHugePageSize,
      .fallback = FallbackPolicy::FallbackToRegularPages,
  });
  CHECK(result);
  CHECK(result.arena);

  const auto addr = reinterpret_cast<std::uintptr_t>(result.arena.data());
  CHECK(addr != 0);
  CHECK(addr % result.arena.page_size() == 0);

  return true;
}

bool test_move_construct_and_assign() {
  auto res_a = HugePageArena::create({
      .size_bytes = DefaultHugePageSize,
      .huge_page_size = DefaultHugePageSize,
      .fallback = FallbackPolicy::FallbackToRegularPages,
  });
  CHECK(res_a && res_a.arena);

  HugePageArena a = std::move(res_a.arena);
  CHECK(!res_a.arena);
  CHECK(res_a.arena.data() == nullptr);
  CHECK(res_a.arena.size() == 0);
  CHECK(res_a.arena.page_size() == 0);
  CHECK(!res_a.arena.is_huge_page());

  std::byte* ptr_a = a.data();
  const std::size_t page_a = a.page_size();
  const bool huge_a = a.is_huge_page();
  ptr_a[0] = std::byte{0x42};

  // Move-construct b from a.
  HugePageArena b(std::move(a));
  CHECK(b);
  CHECK(b.data() == ptr_a);
  CHECK(b.size() == DefaultHugePageSize);
  CHECK(b.page_size() == page_a);
  CHECK(b.is_huge_page() == huge_a);
  CHECK(b.data()[0] == std::byte{0x42});

  CHECK(!a);
  CHECK(a.data() == nullptr);
  CHECK(a.size() == 0);
  CHECK(a.page_size() == 0);
  CHECK(!a.is_huge_page());

  // Move-assign c over live b (must unmap b's old mapping before taking c's).
  auto res_c = HugePageArena::create({
      .size_bytes = DefaultHugePageSize,
      .huge_page_size = DefaultHugePageSize,
      .fallback = FallbackPolicy::FallbackToRegularPages,
  });
  CHECK(res_c && res_c.arena);

  HugePageArena c = std::move(res_c.arena);
  std::byte* ptr_c = c.data();
  ptr_c[0] = std::byte{0x99};

  b = std::move(c);
  CHECK(b);
  CHECK(b.data() == ptr_c);
  CHECK(b.size() == DefaultHugePageSize);
  CHECK(b.data()[0] == std::byte{0x99});

  CHECK(!c);
  CHECK(c.data() == nullptr);
  CHECK(c.size() == 0);
  CHECK(c.page_size() == 0);
  CHECK(!c.is_huge_page());

  return true;
}

bool test_self_move() {
  auto result = HugePageArena::create({
      .size_bytes = DefaultHugePageSize,
      .huge_page_size = DefaultHugePageSize,
      .fallback = FallbackPolicy::FallbackToRegularPages,
  });
  CHECK(result && result.arena);

  HugePageArena arena = std::move(result.arena);
  std::byte* ptr = arena.data();
  const std::size_t size = arena.size();
  const std::size_t page_size = arena.page_size();
  const bool is_huge = arena.is_huge_page();
  ptr[0] = std::byte{0x5A};

  // Alias through a reference so we test the runtime self-move guard cleanly.
  HugePageArena& alias = arena;
  arena = std::move(alias);

  CHECK(arena);
  CHECK(arena.data() == ptr);
  CHECK(arena.size() == size);
  CHECK(arena.page_size() == page_size);
  CHECK(arena.is_huge_page() == is_huge);
  CHECK(arena.data()[0] == std::byte{0x5A});

  return true;
}

bool test_repeated_create_destroy() {
  constexpr int kIterations = 1000;
  for (int i = 0; i < kIterations; ++i) {
    auto result = HugePageArena::create({
        .size_bytes = DefaultHugePageSize,
        .huge_page_size = DefaultHugePageSize,
        .fallback = FallbackPolicy::FallbackToRegularPages,
    });
    CHECK(result && result.arena);
    CHECK(result.arena.size() == DefaultHugePageSize);

    auto mem = result.arena.bytes();
    const auto tag = static_cast<std::byte>(i % 251);
    mem.front() = tag;
    mem.back() = tag;
    CHECK(mem.front() == tag);
    CHECK(mem.back() == tag);
  }

  return true;
}

struct TestCase {
  const char* name;
  bool (*fn)();
};

}  // namespace

int main() {
  constexpr TestCase kTests[] = {
      {"invalid_inputs", test_invalid_inputs},
      {"unsupported_size_fails_even_with_fallback", test_unsupported_size_fails_even_with_fallback},
      {"strict_hugetlb_fails_when_unavailable", test_strict_hugetlb_fails_when_unavailable},
      {"explicit_fallback", test_explicit_fallback},
      {"base_pointer_alignment", test_base_pointer_alignment},
      {"move_construct_and_assign", test_move_construct_and_assign},
      {"self_move", test_self_move},
      {"repeated_create_destroy", test_repeated_create_destroy},
  };

  int failures = 0;
  for (const TestCase& test : kTests) {
    if (test.fn()) {
      std::cout << "[PASS] " << test.name << "\n";
    } else {
      std::cout << "[FAIL] " << test.name << "\n";
      ++failures;
    }
  }

  return failures == 0 ? 0 : 1;
}
