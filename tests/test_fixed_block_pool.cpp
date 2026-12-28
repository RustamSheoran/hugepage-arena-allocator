#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <span>

#include "hugepage_arena/fixed_block_pool.hpp"

#define CHECK(expr)                                                           \
  do {                                                                        \
    if (!(expr)) {                                                            \
      std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #expr "\n"; \
      return false;                                                           \
    }                                                                         \
  } while (false)

namespace {

using hugepage_arena::FixedBlockPool;

bool test_empty_and_invalid_config() {
  FixedBlockPool empty;
  CHECK(empty.data() == nullptr);
  CHECK(empty.capacity() == 0);
  CHECK(empty.used() == 0);
  CHECK(empty.available() == 0);
  CHECK(empty.allocate_index() == FixedBlockPool::InvalidIndex);
  CHECK(empty.allocate() == nullptr);

  FixedBlockPool empty_span(std::span<std::byte>{}, 16, 8);
  CHECK(empty_span.capacity() == 0);
  CHECK(empty_span.allocate() == nullptr);

  alignas(64) std::array<std::byte, 256> buf{};

  FixedBlockPool zero_block(buf, 0, 8);
  CHECK(zero_block.capacity() == 0);

  for (std::size_t bad_align : {std::size_t{0}, std::size_t{3}, std::size_t{48}}) {
    FixedBlockPool bad_pool(buf, 16, bad_align);
    CHECK(bad_pool.capacity() == 0);
    CHECK(bad_pool.allocate() == nullptr);
  }

  // Region smaller than one aligned block yields capacity 0.
  std::span<std::byte> tiny(buf.data(), 32);
  FixedBlockPool too_small(tiny, 40, 64);
  CHECK(too_small.capacity() == 0);
  CHECK(too_small.allocate_index() == FixedBlockPool::InvalidIndex);

  return true;
}

bool test_stride_rounding_and_misaligned_base() {
  alignas(64) std::array<std::byte, 512> buf{};

  // Minimum block size & alignment enforced for intrusive uint32_t links.
  FixedBlockPool tiny_pool(buf, 1, 1);
  CHECK(tiny_pool.block_size() == 1);
  CHECK(tiny_pool.block_alignment() == alignof(std::uint32_t));
  CHECK(tiny_pool.block_stride() == sizeof(std::uint32_t));
  CHECK(tiny_pool.capacity() == static_cast<std::uint32_t>(buf.size() / sizeof(std::uint32_t)));

  // Non-multiple size rounds stride up to alignment.
  FixedBlockPool pool_10(buf, 10, 8);
  CHECK(pool_10.block_size() == 10);
  CHECK(pool_10.block_alignment() == 8);
  CHECK(pool_10.block_stride() == 16);
  CHECK(pool_10.capacity() == static_cast<std::uint32_t>(buf.size() / 16));

  // Misaligned base pointer with 64-byte alignment.
  std::span<std::byte> misaligned(buf.data() + 5, buf.size() - 5);
  FixedBlockPool pool_64(misaligned, 50, 64);
  CHECK(pool_64.block_stride() == 64);
  CHECK(reinterpret_cast<std::uintptr_t>(pool_64.data()) % 64 == 0);
  // 512 - 5 = 507 bytes; skipping 59 bytes to next 64B boundary leaves 448 B = 7 blocks.
  CHECK(pool_64.capacity() == 7);

  for (std::uint32_t i = 0; i < pool_64.capacity(); ++i) {
    void* ptr = pool_64.allocate();
    CHECK(ptr != nullptr);
    CHECK(reinterpret_cast<std::uintptr_t>(ptr) % 64 == 0);
  }
  CHECK(pool_64.allocate() == nullptr);

  return true;
}

struct TestCase {
  const char* name;
  bool (*fn)();
};

}  // namespace

int main() {
  constexpr TestCase kTests[] = {
      {"empty_and_invalid_config", test_empty_and_invalid_config},
      {"stride_rounding_and_misaligned_base", test_stride_rounding_and_misaligned_base},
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

  std::cout << "\nSummary: " << passed << " passed, " << failures << " failed\n";
  return failures == 0 ? 0 : 1;
}
