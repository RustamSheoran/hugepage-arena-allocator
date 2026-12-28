#include <sched.h>
#include <time.h>
#include <x86intrin.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <memory_resource>
#include <string_view>
#include <vector>

#include "hugepage_arena/fixed_block_pool.hpp"
#include "hugepage_arena/monotonic_arena.hpp"

namespace {

using hugepage_arena::CacheLineSize;
using hugepage_arena::FixedBlockPool;
using hugepage_arena::MonotonicArena;

constexpr std::size_t kObjectSize = 64;
constexpr std::size_t kObjectAlign = 64;
constexpr std::size_t kWarmupOps = 20000;
constexpr std::size_t kSampleOps = 100000;
constexpr std::size_t kPoolSlots = 4096;
constexpr std::size_t kLiveWindow = 1024;
constexpr std::size_t kBackingBytes = 16ULL * 1024ULL * 1024ULL;  // 16 MiB

template <typename T>
inline void do_not_optimize(const T& value) noexcept {
  asm volatile("" : : "r,m"(value) : "memory");
}

inline std::uint64_t rdtsc_start() noexcept {
  _mm_lfence();
  const std::uint64_t tsc = __rdtsc();
  _mm_lfence();
  return tsc;
}

inline std::uint64_t rdtscp_end() noexcept {
  unsigned int aux = 0;
  const std::uint64_t tsc = __rdtscp(&aux);
  _mm_lfence();
  return tsc;
}

inline std::uint64_t monotonic_raw_ns() noexcept {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
  return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
         static_cast<std::uint64_t>(ts.tv_nsec);
}

double calibrate_cycles_per_ns() noexcept {
  const std::uint64_t ns0 = monotonic_raw_ns();
  const std::uint64_t c0 = rdtsc_start();
  while (monotonic_raw_ns() - ns0 < 100'000'000ULL) {
    _mm_pause();
  }
  const std::uint64_t c1 = rdtscp_end();
  const std::uint64_t ns1 = monotonic_raw_ns();
  return static_cast<double>(c1 - c0) / static_cast<double>(ns1 - ns0);
}

std::uint64_t percentile(const std::vector<std::uint64_t>& sorted, double p) noexcept {
  if (sorted.empty()) {
    return 0;
  }
  const auto idx = static_cast<std::size_t>(static_cast<double>(sorted.size() - 1) * p);
  return sorted[idx];
}

void print_header(std::string_view title) {
  std::cout << "\n=== " << title << " ===\n";
  std::cout << std::left << std::setw(34) << "Allocator" << std::right << std::setw(8) << "p50(c)"
            << std::setw(9) << "p50(ns)" << std::setw(9) << "p99(c)" << std::setw(10) << "p99.9(c)"
            << std::setw(11) << "p99.99(c)" << std::setw(10) << "max(c)" << "\n";
  std::cout << std::string(91, '-') << "\n";
}

void print_row(std::string_view name, std::vector<std::uint64_t>& samples, double cyc_per_ns) {
  std::sort(samples.begin(), samples.end());
  const std::uint64_t p50 = percentile(samples, 0.50);
  const std::uint64_t p99 = percentile(samples, 0.99);
  const std::uint64_t p999 = percentile(samples, 0.999);
  const std::uint64_t p9999 = percentile(samples, 0.9999);
  const std::uint64_t mx = samples.back();
  const double p50_ns = static_cast<double>(p50) / cyc_per_ns;

  std::cout << std::left << std::setw(34) << name << std::right << std::setw(8) << p50
            << std::setw(9) << std::fixed << std::setprecision(1) << p50_ns << std::setw(9) << p99
            << std::setw(10) << p999 << std::setw(11) << p9999 << std::setw(10) << mx << "\n";
}

void measure_timer_overhead(double cyc_per_ns) {
  std::vector<std::uint64_t> samples(kSampleOps);
  for (std::size_t i = 0; i < kWarmupOps; ++i) {
    const std::uint64_t t0 = rdtsc_start();
    const std::uint64_t t1 = rdtscp_end();
    do_not_optimize(t1 - t0);
  }
  for (std::size_t i = 0; i < kSampleOps; ++i) {
    const std::uint64_t t0 = rdtsc_start();
    const std::uint64_t t1 = rdtscp_end();
    samples[i] = t1 - t0;
  }
  print_header("Timer overhead (rdtsc + lfence .. rdtscp + lfence)");
  print_row("empty pair (baseline floor)", samples, cyc_per_ns);
}

void bench_bump_allocators(double cyc_per_ns) {
  print_header("Scenario A: Bump allocation (64 B, align 64, pre-allocated 16 MiB)");

  // Shared pre-faulted backing storage (ordinary 4 KiB pages via aligned_alloc).
  auto* raw_buf = static_cast<std::byte*>(std::aligned_alloc(4096, kBackingBytes));
  std::fill_n(raw_buf, kBackingBytes, std::byte{0});
  std::span<std::byte> backing(raw_buf, kBackingBytes);

  std::vector<std::uint64_t> samples(kSampleOps);

  // 1. MonotonicArena
  {
    MonotonicArena arena(backing);
    for (std::size_t i = 0; i < kWarmupOps; ++i) {
      void* p = arena.allocate(kObjectSize, kObjectAlign);
      do_not_optimize(p);
      if (arena.remaining() < kObjectSize) {
        arena.reset();
      }
    }
    arena.reset();
    for (std::size_t i = 0; i < kSampleOps; ++i) {
      if (arena.remaining() < kObjectSize) {
        arena.reset();
      }
      const std::uint64_t t0 = rdtsc_start();
      void* p = arena.allocate(kObjectSize, kObjectAlign);
      const std::uint64_t t1 = rdtscp_end();
      do_not_optimize(p);
      samples[i] = t1 - t0;
    }
    print_row("MonotonicArena::allocate", samples, cyc_per_ns);
  }

  // 2. std::pmr::monotonic_buffer_resource (same backing buffer, null upstream).
  {
    std::pmr::monotonic_buffer_resource mr(raw_buf, kBackingBytes,
                                           std::pmr::null_memory_resource());
    for (std::size_t i = 0; i < kWarmupOps; ++i) {
      void* p = mr.allocate(kObjectSize, kObjectAlign);
      do_not_optimize(p);
    }
    mr.release();
    std::pmr::monotonic_buffer_resource mr_timed(raw_buf, kBackingBytes,
                                                 std::pmr::null_memory_resource());
    for (std::size_t i = 0; i < kSampleOps; ++i) {
      const std::uint64_t t0 = rdtsc_start();
      void* p = mr_timed.allocate(kObjectSize, kObjectAlign);
      const std::uint64_t t1 = rdtscp_end();
      do_not_optimize(p);
      samples[i] = t1 - t0;
    }
    print_row("std::pmr::monotonic_buffer", samples, cyc_per_ns);
  }

  // 3. malloc (freed outside timing loop so we isolate allocation cost).
  {
    std::vector<void*> ptrs(kSampleOps, nullptr);
    for (std::size_t i = 0; i < kWarmupOps; ++i) {
      void* p = std::malloc(kObjectSize);
      do_not_optimize(p);
      std::free(p);
    }
    for (std::size_t i = 0; i < kSampleOps; ++i) {
      const std::uint64_t t0 = rdtsc_start();
      void* p = std::malloc(kObjectSize);
      const std::uint64_t t1 = rdtscp_end();
      do_not_optimize(p);
      ptrs[i] = p;
      samples[i] = t1 - t0;
    }
    for (void* p : ptrs) {
      std::free(p);
    }
    print_row("std::malloc(64) [alloc only]", samples, cyc_per_ns);
  }

  std::free(raw_buf);
}

void bench_pool_churn(double cyc_per_ns) {
  print_header("Scenario B: Fixed-size alloc+free churn (64 B, 1024 live window)");

  constexpr std::size_t kPoolBytes = kPoolSlots * kObjectSize;
  auto* raw_buf = static_cast<std::byte*>(std::aligned_alloc(4096, kPoolBytes));
  std::fill_n(raw_buf, kPoolBytes, std::byte{0});
  std::span<std::byte> backing(raw_buf, kPoolBytes);

  std::vector<std::uint64_t> samples(kSampleOps);

  // 1. FixedBlockPool (index API)
  {
    FixedBlockPool pool(backing, kObjectSize, kObjectAlign);
    std::array<std::uint32_t, kLiveWindow> live{};
    for (std::size_t i = 0; i < kLiveWindow; ++i) {
      live[i] = pool.allocate_index();
    }
    for (std::size_t i = 0; i < kWarmupOps; ++i) {
      const std::size_t slot = i % kLiveWindow;
      pool.deallocate_index(live[slot]);
      live[slot] = pool.allocate_index();
      do_not_optimize(live[slot]);
    }
    for (std::size_t i = 0; i < kSampleOps; ++i) {
      const std::size_t slot = i % kLiveWindow;
      const std::uint64_t t0 = rdtsc_start();
      pool.deallocate_index(live[slot]);
      const std::uint32_t idx = pool.allocate_index();
      const std::uint64_t t1 = rdtscp_end();
      live[slot] = idx;
      do_not_optimize(idx);
      samples[i] = t1 - t0;
    }
    print_row("FixedBlockPool (index free+alloc)", samples, cyc_per_ns);
  }

  // 2. FixedBlockPool (pointer API)
  {
    FixedBlockPool pool(backing, kObjectSize, kObjectAlign);
    std::array<void*, kLiveWindow> live{};
    for (std::size_t i = 0; i < kLiveWindow; ++i) {
      live[i] = pool.allocate();
    }
    for (std::size_t i = 0; i < kWarmupOps; ++i) {
      const std::size_t slot = i % kLiveWindow;
      pool.deallocate(live[slot]);
      live[slot] = pool.allocate();
      do_not_optimize(live[slot]);
    }
    for (std::size_t i = 0; i < kSampleOps; ++i) {
      const std::size_t slot = i % kLiveWindow;
      const std::uint64_t t0 = rdtsc_start();
      pool.deallocate(live[slot]);
      void* p = pool.allocate();
      const std::uint64_t t1 = rdtscp_end();
      live[slot] = p;
      do_not_optimize(p);
      samples[i] = t1 - t0;
    }
    print_row("FixedBlockPool (ptr free+alloc)", samples, cyc_per_ns);
  }

  // 3. std::pmr::unsynchronized_pool_resource
  {
    std::pmr::pool_options opts{};
    opts.largest_required_pool_block = kObjectSize;
    std::pmr::unsynchronized_pool_resource pool(opts);
    std::array<void*, kLiveWindow> live{};
    for (std::size_t i = 0; i < kLiveWindow; ++i) {
      live[i] = pool.allocate(kObjectSize, kObjectAlign);
    }
    for (std::size_t i = 0; i < kWarmupOps; ++i) {
      const std::size_t slot = i % kLiveWindow;
      pool.deallocate(live[slot], kObjectSize, kObjectAlign);
      live[slot] = pool.allocate(kObjectSize, kObjectAlign);
      do_not_optimize(live[slot]);
    }
    for (std::size_t i = 0; i < kSampleOps; ++i) {
      const std::size_t slot = i % kLiveWindow;
      const std::uint64_t t0 = rdtsc_start();
      pool.deallocate(live[slot], kObjectSize, kObjectAlign);
      void* p = pool.allocate(kObjectSize, kObjectAlign);
      const std::uint64_t t1 = rdtscp_end();
      live[slot] = p;
      do_not_optimize(p);
      samples[i] = t1 - t0;
    }
    for (void* p : live) {
      pool.deallocate(p, kObjectSize, kObjectAlign);
    }
    print_row("pmr::unsynchronized_pool", samples, cyc_per_ns);
  }

  // 4. malloc / free
  {
    std::array<void*, kLiveWindow> live{};
    for (std::size_t i = 0; i < kLiveWindow; ++i) {
      live[i] = std::malloc(kObjectSize);
    }
    for (std::size_t i = 0; i < kWarmupOps; ++i) {
      const std::size_t slot = i % kLiveWindow;
      std::free(live[slot]);
      live[slot] = std::malloc(kObjectSize);
      do_not_optimize(live[slot]);
    }
    for (std::size_t i = 0; i < kSampleOps; ++i) {
      const std::size_t slot = i % kLiveWindow;
      const std::uint64_t t0 = rdtsc_start();
      std::free(live[slot]);
      void* p = std::malloc(kObjectSize);
      const std::uint64_t t1 = rdtscp_end();
      live[slot] = p;
      do_not_optimize(p);
      samples[i] = t1 - t0;
    }
    for (void* p : live) {
      std::free(p);
    }
    print_row("std::free + std::malloc(64)", samples, cyc_per_ns);
  }

  std::free(raw_buf);
}

void bench_cache_cold(double cyc_per_ns) {
  print_header("Scenario C: Cache-cold single alloc (clflush allocator line first)");

  constexpr std::size_t kColdOps = 20000;
  auto* raw_buf = static_cast<std::byte*>(std::aligned_alloc(4096, kBackingBytes));
  std::fill_n(raw_buf, kBackingBytes, std::byte{0});
  std::span<std::byte> backing(raw_buf, kBackingBytes);

  std::vector<std::uint64_t> samples(kColdOps);

  // MonotonicArena cold
  {
    MonotonicArena arena(backing);
    for (std::size_t i = 0; i < kColdOps; ++i) {
      if (arena.remaining() < kObjectSize) {
        arena.reset();
      }
      _mm_clflush(&arena);
      _mm_mfence();
      const std::uint64_t t0 = rdtsc_start();
      void* p = arena.allocate(kObjectSize, CacheLineSize);
      const std::uint64_t t1 = rdtscp_end();
      do_not_optimize(p);
      samples[i] = t1 - t0;
    }
    print_row("MonotonicArena (cold)", samples, cyc_per_ns);
  }

  // FixedBlockPool cold
  {
    FixedBlockPool pool(backing, kObjectSize, CacheLineSize);
    for (std::size_t i = 0; i < kColdOps; ++i) {
      if (pool.available() == 0) {
        pool.reset();
      }
      _mm_clflush(&pool);
      _mm_mfence();
      const std::uint64_t t0 = rdtsc_start();
      void* p = pool.allocate();
      const std::uint64_t t1 = rdtscp_end();
      do_not_optimize(p);
      samples[i] = t1 - t0;
    }
    print_row("FixedBlockPool (cold)", samples, cyc_per_ns);
  }

  std::free(raw_buf);
}

}  // namespace

int main() {
  std::cout << "Running on logical CPU: " << sched_getcpu() << "\n";
  const double cyc_per_ns = calibrate_cycles_per_ns();
  std::cout << "Calibrated TSC rate: " << std::fixed << std::setprecision(3) << cyc_per_ns
            << " cycles/ns (" << (cyc_per_ns * 1000.0) << " MHz)\n";
  std::cout << "NOTE: reported cycles INCLUDE the empty timer floor printed below.\n";

  measure_timer_overhead(cyc_per_ns);
  bench_bump_allocators(cyc_per_ns);
  bench_pool_churn(cyc_per_ns);
  bench_cache_cold(cyc_per_ns);
  return 0;
}
