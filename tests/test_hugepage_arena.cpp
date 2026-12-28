#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <iostream>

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
