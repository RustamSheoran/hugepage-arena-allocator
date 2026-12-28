#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <span>
#include <utility>

#include "hugepage_arena/fixed_block_pool.hpp"
#include "hugepage_arena/hugepage_arena.hpp"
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

using hugepage_arena::CacheLineSize;
using hugepage_arena::CachePairSize;
using hugepage_arena::DefaultHugePageSize;
using hugepage_arena::FallbackPolicy;
using hugepage_arena::FixedBlockPool;
using hugepage_arena::HugePageArena;
using hugepage_arena::MonotonicArena;
using hugepage_arena::PrefaultPolicy;
using hugepage_arena::slice_aligned;

constexpr std::size_t kOneMiB = 1024ULL * 1024ULL;

struct ScratchEvent {
  std::uint64_t seq;
  std::uint64_t price;
  std::uint32_t qty;
  std::uint32_t symbol_id;
};

struct OrderNode {
  std::uint64_t order_id;
  std::uint64_t price;
  std::uint32_t qty;
  std::uint32_t prev_idx;
  std::uint32_t next_idx;
  std::uint32_t side;
  std::byte padding[32];
};
static_assert(sizeof(OrderNode) == 64);

HugePageArena make_arena(std::size_t size_bytes) {
  auto result = HugePageArena::create({
      .size_bytes = size_bytes,
      .huge_page_size = DefaultHugePageSize,
      .fallback = FallbackPolicy::FallbackToRegularPages,
      .prefault = PrefaultPolicy::TouchPages,
  });
  return std::move(result.arena);
}

bool test_shared_sliced_arena() {
  HugePageArena backing = make_arena(DefaultHugePageSize);
  CHECK(backing);

  std::cout << "       backing: " << (backing.is_huge_page() ? "HugeTLB " : "regular ")
            << (backing.page_size() / 1024) << " KiB\n";

  std::span<std::byte> remaining = backing.bytes();
  auto scratch_region = slice_aligned(remaining, kOneMiB, CacheLineSize);
  auto pool_region = slice_aligned(remaining, kOneMiB, CachePairSize);
  CHECK(scratch_region.size() == kOneMiB);
  CHECK(pool_region.size() == kOneMiB);

  const auto scratch_start = reinterpret_cast<std::uintptr_t>(scratch_region.data());
  const auto pool_start = reinterpret_cast<std::uintptr_t>(pool_region.data());
  CHECK(scratch_start % CacheLineSize == 0);
  CHECK(pool_start % CachePairSize == 0);
  CHECK(scratch_start + scratch_region.size() <= pool_start);

  MonotonicArena scratch(scratch_region);
  FixedBlockPool pool(pool_region, sizeof(OrderNode), CacheLineSize);
  CHECK(pool.capacity() == static_cast<std::uint32_t>(kOneMiB / 64));

  // Keep a live order in the pool across scratch fills and resets.
  OrderNode* resting = pool.create<OrderNode>();
  CHECK(resting != nullptr);
  resting->order_id = 0xDEADBEEFCAFEULL;
  resting->price = 152500;
  resting->qty = 100;

  auto* scratch_bytes = static_cast<std::byte*>(scratch.allocate(kOneMiB, CacheLineSize));
  CHECK(scratch_bytes != nullptr);
  scratch_bytes[0] = std::byte{0xAA};
  scratch_bytes[kOneMiB - 1] = std::byte{0xBB};
  scratch.reset();

  // Resetting MonotonicArena must never disturb live pool entries.
  CHECK(resting->order_id == 0xDEADBEEFCAFEULL);
  CHECK(resting->price == 152500);
  CHECK(resting->qty == 100);

  pool.destroy(resting);
  CHECK(pool.used() == 0);
  CHECK(scratch.used() == 0);

  return true;
}

bool test_separate_arenas() {
  HugePageArena scratch_backing = make_arena(DefaultHugePageSize);
  HugePageArena pool_backing = make_arena(DefaultHugePageSize);
  CHECK(scratch_backing && pool_backing);

  const auto s_start = reinterpret_cast<std::uintptr_t>(scratch_backing.data());
  const auto p_start = reinterpret_cast<std::uintptr_t>(pool_backing.data());
  CHECK(s_start + scratch_backing.size() <= p_start || p_start + pool_backing.size() <= s_start);

  MonotonicArena scratch(scratch_backing.bytes());
  FixedBlockPool pool(pool_backing.bytes(), sizeof(OrderNode), CacheLineSize);

  const std::uint32_t idx = pool.allocate_index();
  CHECK(idx != FixedBlockPool::InvalidIndex);
  auto* order = reinterpret_cast<OrderNode*>(pool.at(idx));
  order->order_id = 777;
  order->qty = 42;

  auto* buf = static_cast<std::byte*>(scratch.allocate(4096, CacheLineSize));
  CHECK(buf != nullptr);
  buf[0] = std::byte{0x55};

  // Tear down scratch arena early; pool arena must remain completely valid.
  {
    HugePageArena drop = std::move(scratch_backing);
    (void)drop;
  }
  CHECK(!scratch_backing);
  CHECK(pool_backing);
  CHECK(order->order_id == 777);
  CHECK(order->qty == 42);

  pool.deallocate_index(idx);
  CHECK(pool.used() == 0);

  return true;
}

bool test_market_data_cycle_simulation() {
  HugePageArena backing = make_arena(DefaultHugePageSize);
  CHECK(backing);

  std::span<std::byte> remaining = backing.bytes();
  MonotonicArena scratch(slice_aligned(remaining, kOneMiB, CacheLineSize));
  FixedBlockPool pool(slice_aligned(remaining, kOneMiB, CachePairSize), sizeof(OrderNode),
                      CacheLineSize);

  // Track up to 128 resting orders by 32-bit slab index (itch-xsk style).
  constexpr std::size_t kMaxResting = 128;
  std::array<std::uint32_t, kMaxResting> active{};
  active.fill(FixedBlockPool::InvalidIndex);

  constexpr std::uint64_t kCycles = 1000;
  for (std::uint64_t cycle = 0; cycle < kCycles; ++cycle) {
    // Allocate short-lived scratch events for this feed cycle.
    constexpr std::size_t kEventsPerCycle = 32;
    for (std::size_t e = 0; e < kEventsPerCycle; ++e) {
      auto* ev =
          static_cast<ScratchEvent*>(scratch.allocate(sizeof(ScratchEvent), alignof(ScratchEvent)));
      CHECK(ev != nullptr);
      ev->seq = cycle * kEventsPerCycle + e;
      ev->price = 10000 + e;
      ev->qty = static_cast<std::uint32_t>(e + 1);
      ev->symbol_id = static_cast<std::uint32_t>(cycle % 16);
    }

    // Churn one persistent resting order slot per cycle.
    const std::size_t slot = static_cast<std::size_t>(cycle % kMaxResting);
    if (active[slot] != FixedBlockPool::InvalidIndex) {
      auto* old_order = reinterpret_cast<OrderNode*>(pool.at(active[slot]));
      CHECK(old_order->order_id == cycle - kMaxResting);
      CHECK(old_order->qty == static_cast<std::uint32_t>(slot + 1));
      pool.deallocate_index(active[slot]);
      active[slot] = FixedBlockPool::InvalidIndex;
    }

    const std::uint32_t idx = pool.allocate_index();
    CHECK(idx != FixedBlockPool::InvalidIndex);
    auto* new_order = reinterpret_cast<OrderNode*>(pool.at(idx));
    new_order->order_id = cycle;
    new_order->price = 50000 + cycle;
    new_order->qty = static_cast<std::uint32_t>(slot + 1);
    new_order->prev_idx = FixedBlockPool::InvalidIndex;
    new_order->next_idx = FixedBlockPool::InvalidIndex;
    active[slot] = idx;

    scratch.reset();
    CHECK(scratch.used() == 0);
  }

  // Cancel all remaining resting orders and verify full reclamation.
  for (std::size_t slot = 0; slot < kMaxResting; ++slot) {
    CHECK(active[slot] != FixedBlockPool::InvalidIndex);
    auto* order = reinterpret_cast<OrderNode*>(pool.at(active[slot]));
    CHECK(order->qty == static_cast<std::uint32_t>(slot + 1));
    pool.deallocate_index(active[slot]);
  }
  CHECK(pool.used() == 0);

  return true;
}

bool test_pressure_and_recovery() {
  HugePageArena backing = make_arena(DefaultHugePageSize);
  CHECK(backing);

  std::span<std::byte> remaining = backing.bytes();
  MonotonicArena scratch(slice_aligned(remaining, kOneMiB, CacheLineSize));
  FixedBlockPool pool(slice_aligned(remaining, kOneMiB, CachePairSize), sizeof(OrderNode),
                      CacheLineSize);

  // Exhaust scratch completely.
  std::size_t scratch_allocs = 0;
  while (auto* p = static_cast<std::byte*>(scratch.allocate(4096, CacheLineSize))) {
    p[0] = std::byte{0xCC};
    p[4095] = std::byte{0xDD};
    ++scratch_allocs;
  }
  CHECK(scratch_allocs == kOneMiB / 4096);
  CHECK(scratch.remaining() == 0);

  // Exhaust pool completely and stamp every slot.
  const std::uint32_t cap = pool.capacity();
  for (std::uint32_t i = 0; i < cap; ++i) {
    const std::uint32_t idx = pool.allocate_index();
    CHECK(idx == i);
    auto* order = reinterpret_cast<OrderNode*>(pool.at(idx));
    order->order_id = i;
    order->qty = i + 1;
  }
  CHECK(pool.allocate_index() == FixedBlockPool::InvalidIndex);
  CHECK(pool.available() == 0);

  // Reset scratch and verify every single pool slot stayed intact.
  scratch.reset();
  CHECK(scratch.allocate(kOneMiB, CacheLineSize) != nullptr);
  for (std::uint32_t i = 0; i < cap; ++i) {
    const auto* order = reinterpret_cast<const OrderNode*>(pool.at(i));
    CHECK(order->order_id == i);
    CHECK(order->qty == i + 1);
  }

  // Free all pool slots and verify full recovery.
  for (std::uint32_t i = 0; i < cap; ++i) {
    pool.deallocate_index(i);
  }
  CHECK(pool.used() == 0);
  CHECK(pool.available() == cap);

  return true;
}

struct TestCase {
  const char* name;
  bool (*fn)();
};

}  // namespace

int main() {
  constexpr TestCase kTests[] = {
      {"shared_sliced_arena", test_shared_sliced_arena},
      {"separate_arenas", test_separate_arenas},
      {"market_data_cycle_simulation", test_market_data_cycle_simulation},
      {"pressure_and_recovery", test_pressure_and_recovery},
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
