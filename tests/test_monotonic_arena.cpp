#include <array>
#include <cstddef>
#include <iostream>
#include <span>

#include "hugepage_arena/monotonic_arena.hpp"

#define CHECK(expr)                                                           \
  do {                                                                        \
    if (!(expr)) {                                                            \
      std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #expr "\n"; \
      return false;                                                           \
    }                                                                         \
  } while (false)

namespace {

using hugepage_arena::MonotonicArena;

bool test_zero_size_and_empty_arena() {
  MonotonicArena empty;
  CHECK(empty.data() == nullptr);
  CHECK(empty.capacity() == 0);
  CHECK(empty.used() == 0);
  CHECK(empty.remaining() == 0);
  CHECK(empty.allocate(1, 8) == nullptr);
  CHECK(empty.allocate(0, 8) == nullptr);

  MonotonicArena empty_span(std::span<std::byte>{});
  CHECK(empty_span.data() == nullptr);
  CHECK(empty_span.capacity() == 0);
  CHECK(empty_span.allocate(1, 8) == nullptr);

  alignas(64) std::array<std::byte, 256> buf{};
  MonotonicArena arena(buf);
  CHECK(arena.capacity() == buf.size());
  CHECK(arena.used() == 0);
  CHECK(arena.remaining() == buf.size());
  CHECK(arena.allocate(0, 8) == nullptr);
  CHECK(arena.used() == 0);
  CHECK(arena.remaining() == buf.size());

  return true;
}

bool test_invalid_alignments() {
  alignas(64) std::array<std::byte, 256> buf{};
  MonotonicArena arena(buf);

  void* first = arena.allocate(16, 8);
  CHECK(first != nullptr);
  const std::size_t used_before = arena.used();

  constexpr std::size_t kBadAlignments[] = {0, 3, 5, 6, 12, 48, 100};
  for (std::size_t align : kBadAlignments) {
    CHECK(arena.allocate(8, align) == nullptr);
    CHECK(arena.used() == used_before);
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
      {"zero_size_and_empty_arena", test_zero_size_and_empty_arena},
      {"invalid_alignments", test_invalid_alignments},
  };

  std::size_t passed = 0;
  std::size_t failures = 0;
  for (const TestCase& test : kTests) {
    if (test.fn()) {
      std::cout << "[PASS] " << test.name << "\n";
      ++passed;
    } else {
      std::cout << "[FAIL] " << test.name << "\n";
      ++failures;
    }
  }

  std::cout << "\nSummary: " << passed << " passed, " << failures
            << " failed\n";
  return failures == 0 ? 0 : 1;
}
