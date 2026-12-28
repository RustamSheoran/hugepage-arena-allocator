#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <span>
#include <stdexcept>
#include <utility>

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

bool test_lazy_sequential_and_lifo_reuse() {
  alignas(64) std::array<std::byte, 512> buf{};
  FixedBlockPool pool(buf, 64, 64);
  CHECK(pool.capacity() == 8);

  // Lazy high-water mark hands out 0, 1, 2, 3 sequentially.
  CHECK(pool.allocate_index() == 0);
  CHECK(pool.allocate_index() == 1);
  CHECK(pool.allocate_index() == 2);
  CHECK(pool.allocate_index() == 3);
  CHECK(pool.used() == 4);
  CHECK(pool.available() == 4);

  // Free 1 then 3 -> LIFO order must pop 3 first, then 1.
  pool.deallocate_index(1);
  pool.deallocate_index(3);
  CHECK(pool.used() == 2);
  CHECK(pool.available() == 6);

  CHECK(pool.allocate_index() == 3);
  CHECK(pool.allocate_index() == 1);
  CHECK(pool.used() == 4);

  // Free list is now empty -> resumes sequential bump at 4.
  CHECK(pool.allocate_index() == 4);
  CHECK(pool.used() == 5);

  return true;
}

bool test_exhaustion_and_recovery() {
  alignas(64) std::array<std::byte, 256> buf{};
  FixedBlockPool pool(buf, 32, 32);
  CHECK(pool.capacity() == 8);

  // Fill pool completely and stamp each live slot with its own tag byte.
  for (std::uint32_t i = 0; i < pool.capacity(); ++i) {
    const std::uint32_t idx = pool.allocate_index();
    CHECK(idx == i);
    std::byte* slot = pool.at(idx);
    const auto tag = static_cast<std::byte>(0xA0 + i);
    for (std::size_t b = 0; b < pool.block_size(); ++b) {
      slot[b] = tag;
    }
  }

  CHECK(pool.used() == pool.capacity());
  CHECK(pool.available() == 0);
  CHECK(pool.allocate_index() == FixedBlockPool::InvalidIndex);
  CHECK(pool.allocate() == nullptr);

  // Free two interior slots and verify live neighbors stay untouched.
  pool.deallocate_index(2);
  pool.deallocate_index(5);
  CHECK(pool.available() == 2);
  CHECK(pool.used() == pool.capacity() - 2);

  for (std::uint32_t i = 0; i < pool.capacity(); ++i) {
    if (i == 2 || i == 5) {
      continue;
    }
    const std::byte* slot = pool.at(i);
    const auto tag = static_cast<std::byte>(0xA0 + i);
    for (std::size_t b = 0; b < pool.block_size(); ++b) {
      CHECK(slot[b] == tag);
    }
  }

  CHECK(pool.allocate_index() == 5);
  CHECK(pool.allocate_index() == 2);
  CHECK(pool.allocate_index() == FixedBlockPool::InvalidIndex);
  CHECK(pool.available() == 0);

  return true;
}

bool test_pointer_api_and_nullptr() {
  alignas(64) std::array<std::byte, 256> buf{};
  FixedBlockPool pool(buf, 32, 32);

  // deallocate(nullptr) must be a safe no-op.
  pool.deallocate(nullptr);
  CHECK(pool.used() == 0);

  void* p0 = pool.allocate();
  void* p1 = pool.allocate();
  CHECK(p0 == pool.at(0));
  CHECK(p1 == pool.at(1));
  CHECK(pool.used() == 2);

  pool.deallocate(nullptr);
  CHECK(pool.used() == 2);

  pool.deallocate(p0);
  CHECK(pool.used() == 1);

  void* reused = pool.allocate();
  CHECK(reused == p0);
  CHECK(pool.used() == 2);

  return true;
}

bool test_reset_and_move_semantics() {
  alignas(64) std::array<std::byte, 256> buf{};
  FixedBlockPool pool(buf, 32, 32);

  CHECK(pool.allocate_index() == 0);
  CHECK(pool.allocate_index() == 1);
  pool.deallocate_index(0);
  CHECK(pool.used() == 1);

  pool.reset();
  CHECK(pool.used() == 0);
  CHECK(pool.available() == pool.capacity());
  CHECK(pool.allocate_index() == 0);
  CHECK(pool.used() == 1);

  // Move-construct.
  std::byte* original_base = pool.data();
  FixedBlockPool moved(std::move(pool));
  CHECK(moved.data() == original_base);
  CHECK(moved.used() == 1);
  CHECK(moved.capacity() == 8);
  CHECK(pool.data() == nullptr);
  CHECK(pool.capacity() == 0);
  CHECK(pool.used() == 0);

  // Self-move guard.
  FixedBlockPool& alias = moved;
  moved = std::move(alias);
  CHECK(moved.data() == original_base);
  CHECK(moved.used() == 1);
  CHECK(moved.capacity() == 8);

  // Move-assign into another live pool.
  alignas(64) std::array<std::byte, 128> buf2{};
  FixedBlockPool other(buf2, 64, 64);
  CHECK(other.allocate_index() == 0);
  other = std::move(moved);
  CHECK(other.data() == original_base);
  CHECK(other.used() == 1);
  CHECK(other.capacity() == 8);
  CHECK(moved.data() == nullptr);
  CHECK(moved.capacity() == 0);

  return true;
}

struct Tracked {
  static inline int live_count = 0;

  int id = 0;
  std::uint64_t value = 0;

  Tracked(int i, std::uint64_t v) : id(i), value(v) { ++live_count; }
  ~Tracked() { --live_count; }
};

struct Oversized {
  std::byte data[128]{};
};

struct alignas(64) OverAligned {
  std::uint64_t x = 0;
};

struct MaybeThrow {
  int x = 0;
  explicit MaybeThrow(bool should_throw) : x(42) {
    if (should_throw) {
      throw std::runtime_error("boom");
    }
  }
};

bool test_typed_create_and_destroy() {
  Tracked::live_count = 0;

  alignas(64) std::array<std::byte, 4 * sizeof(Tracked)> buf{};
  FixedBlockPool pool(buf, sizeof(Tracked), alignof(Tracked));
  CHECK(pool.capacity() == 4);

  std::array<Tracked*, 4> items{};
  for (std::size_t i = 0; i < items.size(); ++i) {
    items[i] = pool.create<Tracked>(static_cast<int>(i), static_cast<std::uint64_t>(i * 100));
    CHECK(items[i] != nullptr);
    CHECK(items[i]->id == static_cast<int>(i));
    CHECK(items[i]->value == static_cast<std::uint64_t>(i * 100));
  }
  CHECK(Tracked::live_count == 4);
  CHECK(pool.create<Tracked>(99, 99) == nullptr);
  CHECK(Tracked::live_count == 4);

  pool.destroy<Tracked>(nullptr);
  CHECK(Tracked::live_count == 4);

  for (Tracked* item : items) {
    pool.destroy(item);
  }
  CHECK(Tracked::live_count == 0);
  CHECK(pool.used() == 0);

  // Oversized and over-aligned types must return nullptr in both Debug and
  // Release builds without consuming a slot.
  alignas(64) std::array<std::byte, 256> check_buf{};
  FixedBlockPool check_pool(check_buf, 64, 16);
  CHECK(check_pool.block_size() == 64);
  CHECK(check_pool.block_alignment() == 16);
  CHECK(check_pool.create<Oversized>() == nullptr);
  CHECK(check_pool.used() == 0);
  CHECK(check_pool.create<OverAligned>() == nullptr);
  CHECK(check_pool.used() == 0);

  // Allocate one valid slot and confirm rejected calls still leave used() unchanged.
  Tracked* live = check_pool.create<Tracked>(1, 2);
  CHECK(live != nullptr);
  CHECK(check_pool.used() == 1);
  CHECK(check_pool.create<Oversized>() == nullptr);
  CHECK(check_pool.used() == 1);
  CHECK(check_pool.create<OverAligned>() == nullptr);
  CHECK(check_pool.used() == 1);
  check_pool.destroy(live);
  CHECK(check_pool.used() == 0);

#if defined(__cpp_exceptions)
  alignas(16) std::array<std::byte, 64> exc_buf{};
  FixedBlockPool exc_pool(exc_buf, sizeof(MaybeThrow), alignof(MaybeThrow));
  bool caught = false;
  try {
    (void)exc_pool.create<MaybeThrow>(true);
  } catch (const std::runtime_error&) {
    caught = true;
  }
  CHECK(caught);
  CHECK(exc_pool.used() == 0);

  MaybeThrow* ok = exc_pool.create<MaybeThrow>(false);
  CHECK(ok != nullptr && ok->x == 42);
  exc_pool.destroy(ok);
  CHECK(exc_pool.used() == 0);
#endif

  return true;
}

template <typename Fn>
bool expect_abort(Fn&& fn) {
  std::cout.flush();
  std::cerr.flush();

  const pid_t pid = fork();
  if (pid < 0) {
    return false;
  }
  if (pid == 0) {
    // Silence expected assert message in child.
    const int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
      dup2(devnull, STDERR_FILENO);
      close(devnull);
    }
    fn();
    _exit(0);
  }

  int status = 0;
  if (waitpid(pid, &status, 0) != pid) {
    return false;
  }
  return WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
}

bool test_debug_validation_checks() {
#ifndef NDEBUG
  alignas(64) std::array<std::byte, 256> buf{};
  FixedBlockPool pool(buf, 32, 32);
  const std::uint32_t idx = pool.allocate_index();
  CHECK(idx == 0);

  // Double-free by index.
  CHECK(expect_abort([&] {
    pool.deallocate_index(idx);
    pool.deallocate_index(idx);
  }));

  // Out-of-range / never-allocated index.
  CHECK(expect_abort([&] { pool.deallocate_index(99); }));

  // Misaligned pointer inside pool.
  CHECK(expect_abort([&] { pool.deallocate(pool.at(idx) + 1); }));

  // Foreign pointer outside pool.
  std::byte foreign{};
  CHECK(expect_abort([&] { pool.deallocate(&foreign); }));
#endif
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
      {"lazy_sequential_and_lifo_reuse", test_lazy_sequential_and_lifo_reuse},
      {"exhaustion_and_recovery", test_exhaustion_and_recovery},
      {"pointer_api_and_nullptr", test_pointer_api_and_nullptr},
      {"reset_and_move_semantics", test_reset_and_move_semantics},
      {"typed_create_and_destroy", test_typed_create_and_destroy},
      {"debug_validation_checks", test_debug_validation_checks},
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
