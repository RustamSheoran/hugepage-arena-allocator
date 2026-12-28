#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <span>
#include <utility>

#include "hugepage_arena/monotonic_arena.hpp"
#include "hugepage_arena/slice.hpp"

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

bool test_alignments_and_non_overlap() {
  alignas(4096) std::array<std::byte, 16384> buf{};
  MonotonicArena arena(buf);

  constexpr std::size_t kAlignments[] = {1,  2,   4,   8,   16,   32,
                                         64, 128, 256, 512, 1024, 4096};
  struct Allocation {
    std::byte* ptr;
    std::size_t size;
    std::byte tag;
  };
  std::array<Allocation, std::size(kAlignments)> allocs{};

  std::uintptr_t prev_end = 0;
  for (std::size_t i = 0; i < std::size(kAlignments); ++i) {
    const std::size_t align = kAlignments[i];
    const std::size_t size = 7 + i * 3;
    auto* ptr = static_cast<std::byte*>(arena.allocate(size, align));
    CHECK(ptr != nullptr);

    const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
    CHECK(addr % align == 0);
    CHECK(addr >= prev_end);
    prev_end = addr + size;

    const auto tag = static_cast<std::byte>(0x20 + i);
    for (std::size_t j = 0; j < size; ++j) {
      ptr[j] = tag;
    }
    allocs[i] = {ptr, size, tag};
  }

  // Confirm no later allocation overwrote an earlier one.
  for (const Allocation& a : allocs) {
    for (std::size_t j = 0; j < a.size; ++j) {
      CHECK(a.ptr[j] == a.tag);
    }
  }

  return true;
}

bool test_misaligned_base() {
  alignas(128) std::array<std::byte, 512> buf{};
  std::span<std::byte> misaligned(buf.data() + 3, buf.size() - 3);
  MonotonicArena arena(misaligned);

  void* p64 = arena.allocate(16, 64);
  CHECK(p64 != nullptr);
  CHECK(reinterpret_cast<std::uintptr_t>(p64) % 64 == 0);
  CHECK(arena.used() == 61 + 16);

  void* p128 = arena.allocate(32, 128);
  CHECK(p128 != nullptr);
  CHECK(reinterpret_cast<std::uintptr_t>(p128) % 128 == 0);

  return true;
}

bool test_overflow_and_exact_fit_exhaustion() {
  alignas(64) std::array<std::byte, 128> buf{};
  MonotonicArena arena(buf);

  constexpr std::size_t kMax = std::numeric_limits<std::size_t>::max();
  CHECK(arena.allocate(kMax, 8) == nullptr);
  CHECK(arena.allocate(kMax - 7, 8) == nullptr);
  CHECK(arena.allocate(16, std::size_t{1} << 63) == nullptr);
  CHECK(arena.used() == 0);

  CHECK(arena.allocate(10, 1) != nullptr);
  CHECK(arena.used() == 10);
  CHECK(arena.remaining() == 118);

  // Size exceeds remaining bytes.
  CHECK(arena.allocate(119, 1) == nullptr);
  CHECK(arena.used() == 10);

  // Size fits alone, but alignment padding pushes it past capacity.
  CHECK(arena.allocate(118, 64) == nullptr);
  CHECK(arena.used() == 10);

  // Exact fit leaves zero bytes remaining.
  CHECK(arena.allocate(118, 1) != nullptr);
  CHECK(arena.remaining() == 0);
  CHECK(arena.used() == buf.size());
  CHECK(arena.allocate(1, 1) == nullptr);

  return true;
}

bool test_bulk_reset_and_reuse() {
  alignas(64) std::array<std::byte, 128> buf{};
  MonotonicArena arena(buf);

  void* first = arena.allocate(64, 64);
  CHECK(first != nullptr);
  CHECK(arena.allocate(64, 64) != nullptr);
  CHECK(arena.allocate(1, 1) == nullptr);

  arena.reset();
  CHECK(arena.used() == 0);
  CHECK(arena.remaining() == buf.size());

  void* reused = arena.allocate(64, 64);
  CHECK(reused == first);

  // Quick move check: moved-from arena becomes empty.
  MonotonicArena moved(std::move(arena));
  CHECK(moved.used() == 64);
  CHECK(moved.capacity() == buf.size());
  CHECK(arena.data() == nullptr);
  CHECK(arena.capacity() == 0);
  CHECK(arena.used() == 0);

  return true;
}

bool test_slice_aligned() {
  using hugepage_arena::CacheLineSize;
  using hugepage_arena::CachePairSize;
  using hugepage_arena::slice_aligned;

  alignas(128) std::array<std::byte, 512> buf{};
  std::span<std::byte> remaining(buf.data() + 5, buf.size() - 5);

  auto slice_a = slice_aligned(remaining, 64, CacheLineSize);
  CHECK(slice_a.size() == 64);
  const auto addr_a = reinterpret_cast<std::uintptr_t>(slice_a.data());
  CHECK(addr_a % CacheLineSize == 0);

  auto slice_b = slice_aligned(remaining, 80, CachePairSize);
  CHECK(slice_b.size() == 80);
  const auto addr_b = reinterpret_cast<std::uintptr_t>(slice_b.data());
  CHECK(addr_b % CachePairSize == 0);
  CHECK(addr_a + slice_a.size() <= addr_b);

  // Failed slices must leave `remaining` untouched.
  std::byte* rem_ptr_before = remaining.data();
  const std::size_t rem_size_before = remaining.size();
  constexpr std::size_t kMax = std::numeric_limits<std::size_t>::max();

  CHECK(slice_aligned(remaining, 0, CacheLineSize).empty());
  CHECK(slice_aligned(remaining, 16, 48).empty());
  CHECK(slice_aligned(remaining, rem_size_before + 1, 1).empty());
  CHECK(slice_aligned(remaining, kMax, CacheLineSize).empty());
  CHECK(remaining.data() == rem_ptr_before);
  CHECK(remaining.size() == rem_size_before);

  // Verify two MonotonicArenas operate independently over disjoint slices.
  MonotonicArena arena_a(slice_a);
  MonotonicArena arena_b(slice_b);
  auto* a_bytes = static_cast<std::byte*>(arena_a.allocate(64, 1));
  auto* b_bytes = static_cast<std::byte*>(arena_b.allocate(80, 1));
  CHECK(a_bytes != nullptr && b_bytes != nullptr);
  a_bytes[63] = std::byte{0x11};
  b_bytes[0] = std::byte{0x22};
  arena_a.reset();
  CHECK(b_bytes[0] == std::byte{0x22});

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
      {"alignments_and_non_overlap", test_alignments_and_non_overlap},
      {"misaligned_base", test_misaligned_base},
      {"overflow_and_exact_fit_exhaustion",
       test_overflow_and_exact_fit_exhaustion},
      {"bulk_reset_and_reuse", test_bulk_reset_and_reuse},
      {"slice_aligned", test_slice_aligned},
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
