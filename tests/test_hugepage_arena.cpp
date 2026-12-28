#include <sys/resource.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <utility>

#include "hugepage_arena/hugepage_arena.hpp"

enum class TestStatus { Pass, Fail, Skip };

#define CHECK(expr)                                                           \
  do {                                                                        \
    if (!(expr)) {                                                            \
      std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #expr "\n"; \
      return TestStatus::Fail;                                                \
    }                                                                         \
  } while (false)

namespace {

using hugepage_arena::ArenaErrorCode;
using hugepage_arena::DefaultHugePageSize;
using hugepage_arena::FallbackPolicy;
using hugepage_arena::HugePageArena;
using hugepage_arena::PrefaultPolicy;

bool parse_vma_range(const std::string& line, std::uintptr_t& start, std::uintptr_t& end) {
  char* dash = nullptr;
  const unsigned long long s = std::strtoull(line.c_str(), &dash, 16);
  if (dash == line.c_str() || dash == nullptr || *dash != '-') {
    return false;
  }

  char* after_end = nullptr;
  const unsigned long long e = std::strtoull(dash + 1, &after_end, 16);
  if (after_end == dash + 1 || after_end == nullptr || *after_end != ' ') {
    return false;
  }

  start = static_cast<std::uintptr_t>(s);
  end = static_cast<std::uintptr_t>(e);
  return true;
}

bool line_has_token(const std::string& line, const std::string& token) {
  std::istringstream iss(line);
  std::string word;
  while (iss >> word) {
    if (word == token) {
      return true;
    }
  }
  return false;
}

long measure_touch_minor_faults(std::span<std::byte> mem, std::size_t page_size) {
  rusage before{};
  rusage after{};
  getrusage(RUSAGE_SELF, &before);

  volatile std::byte* p = mem.data();
  for (std::size_t offset = 0; offset < mem.size(); offset += page_size) {
    p[offset] = std::byte{1};
  }

  getrusage(RUSAGE_SELF, &after);
  return after.ru_minflt - before.ru_minflt;
}

TestStatus test_invalid_inputs() {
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

  return TestStatus::Pass;
}

TestStatus test_unsupported_size_fails_even_with_fallback() {
  auto result = HugePageArena::create({
      .size_bytes = 64ULL * 1024ULL,
      .huge_page_size = 64ULL * 1024ULL,
      .fallback = FallbackPolicy::FallbackToRegularPages,
  });
  CHECK(!result);
  CHECK(!result.arena);
  CHECK(result.error.code == ArenaErrorCode::UnsupportedHugePageSize);

  return TestStatus::Pass;
}

TestStatus test_strict_hugetlb_fails_when_unavailable() {
  auto result = HugePageArena::create({
      .size_bytes = DefaultHugePageSize,
      .huge_page_size = DefaultHugePageSize,
      .fallback = FallbackPolicy::StrictHugeTLB,
  });
  if (result) {
    return TestStatus::Skip;
  }

  CHECK(!result.arena);
  CHECK(result.error.code == ArenaErrorCode::MappingFailed);
  CHECK(result.error.sys_errno == ENOMEM);

  return TestStatus::Pass;
}

TestStatus test_explicit_fallback() {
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
  if (arena.is_huge_page()) {
    CHECK(arena.page_size() == DefaultHugePageSize);
  } else {
    CHECK(arena.page_size() == static_cast<std::size_t>(regular_page));
  }

  auto mem = arena.bytes();
  for (std::size_t i = 0; i < mem.size(); i += arena.page_size()) {
    mem[i] = static_cast<std::byte>(i % 251);
  }
  mem.back() = std::byte{0xA5};

  for (std::size_t i = 0; i < mem.size(); i += arena.page_size()) {
    CHECK(mem[i] == static_cast<std::byte>(i % 251));
  }
  CHECK(mem.back() == std::byte{0xA5});

  return TestStatus::Pass;
}

TestStatus test_base_pointer_alignment() {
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

  return TestStatus::Pass;
}

TestStatus test_move_construct_and_assign() {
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

  return TestStatus::Pass;
}

TestStatus test_self_move() {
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

  return TestStatus::Pass;
}

TestStatus test_repeated_create_destroy() {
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

  return TestStatus::Pass;
}

TestStatus test_prefault_policies() {
  const long regular_page = sysconf(_SC_PAGESIZE);
  CHECK(regular_page > 0);
  const auto touch_stride = static_cast<std::size_t>(regular_page);

  auto lazy = HugePageArena::create({
      .size_bytes = DefaultHugePageSize,
      .huge_page_size = DefaultHugePageSize,
      .fallback = FallbackPolicy::FallbackToRegularPages,
      .prefault = PrefaultPolicy::None,
  });
  CHECK(lazy && lazy.arena);
  const long faults_none = measure_touch_minor_faults(lazy.arena.bytes(), touch_stride);

  auto touched = HugePageArena::create({
      .size_bytes = DefaultHugePageSize,
      .huge_page_size = DefaultHugePageSize,
      .fallback = FallbackPolicy::FallbackToRegularPages,
      .prefault = PrefaultPolicy::TouchPages,
  });
  CHECK(touched && touched.arena);
  const long faults_touch = measure_touch_minor_faults(touched.arena.bytes(), touch_stride);

  auto zeroed = HugePageArena::create({
      .size_bytes = DefaultHugePageSize,
      .huge_page_size = DefaultHugePageSize,
      .fallback = FallbackPolicy::FallbackToRegularPages,
      .prefault = PrefaultPolicy::ZeroFill,
  });
  CHECK(zeroed && zeroed.arena);
  const long faults_zero = measure_touch_minor_faults(zeroed.arena.bytes(), touch_stride);

  // Confirm ZeroFill left all other bytes zeroed.
  for (std::size_t i = 1; i < zeroed.arena.size(); ++i) {
    if (i % touch_stride != 0) {
      CHECK(zeroed.arena.data()[i] == std::byte{0});
    }
  }

  const auto expected_pages = static_cast<long>(lazy.arena.size() / lazy.arena.page_size());
  const long min_expected = (expected_pages > 10) ? (expected_pages * 3 / 4) : expected_pages;

  std::cout << "       minor faults (2 MiB / " << (lazy.arena.page_size() / 1024)
            << " KiB): none=" << faults_none << " touch=" << faults_touch << " zero=" << faults_zero
            << "\n";

#if defined(__SANITIZE_ADDRESS__)
  // Under ASan, touching every 4 KiB offset faults 1:8 shadow-memory pages
  // (64 x 4 KiB pages for a 2 MiB arena) that TouchPages only partially hit.
  (void)min_expected;
  std::cout << "       (skipping strict TouchPages fault bound under ASan)\n";
  CHECK(faults_zero <= 4);
#else
  CHECK(faults_none >= min_expected);
  CHECK(faults_touch <= 4);
  CHECK(faults_zero <= 4);
#endif

  return TestStatus::Pass;
}

TestStatus test_real_hugetlb_smaps() {
  auto result = HugePageArena::create({
      .size_bytes = DefaultHugePageSize,
      .huge_page_size = DefaultHugePageSize,
      .fallback = FallbackPolicy::StrictHugeTLB,
      .prefault = PrefaultPolicy::TouchPages,
  });
  if (!result && result.error.code == ArenaErrorCode::MappingFailed &&
      result.error.sys_errno == ENOMEM) {
    std::cout << "       (reserve pages with: sudo sysctl vm.nr_hugepages=4)\n";
    return TestStatus::Skip;
  }

  CHECK(result && result.arena);
  const auto& arena = result.arena;
  CHECK(arena.is_huge_page());
  CHECK(arena.page_size() == DefaultHugePageSize);

  const auto target = reinterpret_cast<std::uintptr_t>(arena.data());
  CHECK(target % DefaultHugePageSize == 0);

  std::ifstream smaps("/proc/self/smaps");
  CHECK(smaps.is_open());

  bool in_target_vma = false;
  bool found_vma = false;
  bool found_page_size = false;
  bool found_ht_flag = false;

  std::string line;
  while (std::getline(smaps, line)) {
    std::uintptr_t start = 0;
    std::uintptr_t end = 0;
    if (parse_vma_range(line, start, end)) {
      if (in_target_vma) {
        break;
      }
      if (start <= target && target < end) {
        in_target_vma = true;
        found_vma = true;
      }
      continue;
    }

    if (!in_target_vma) {
      continue;
    }

    if (line.rfind("KernelPageSize:", 0) == 0 && line.find("2048 kB") != std::string::npos) {
      found_page_size = true;
    } else if (line.rfind("VmFlags:", 0) == 0 && line_has_token(line, "ht")) {
      found_ht_flag = true;
    }
  }

  CHECK(found_vma);
  CHECK(found_page_size);
  CHECK(found_ht_flag);

  return TestStatus::Pass;
}

struct TestCase {
  const char* name;
  TestStatus (*fn)();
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
      {"prefault_policies", test_prefault_policies},
      {"real_hugetlb_smaps", test_real_hugetlb_smaps},
  };

  std::size_t passed = 0;
  std::size_t failures = 0;
  std::size_t skipped = 0;
  for (const TestCase& test : kTests) {
    const TestStatus status = test.fn();
    if (status == TestStatus::Pass) {
      std::cout << "[PASS] " << test.name << "\n";
      ++passed;
    } else if (status == TestStatus::Skip) {
      std::cout << "[SKIP] " << test.name << "\n";
      ++skipped;
    } else {
      std::cout << "[FAIL] " << test.name << "\n";
      ++failures;
    }
  }

  std::cout << "\nSummary: " << passed << " passed, " << skipped << " skipped, " << failures
            << " failed\n";
  return failures == 0 ? 0 : 1;
}
