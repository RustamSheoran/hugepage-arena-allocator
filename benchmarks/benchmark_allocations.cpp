#include <malloc.h>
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

using hugepage_arena::FixedBlockPool;
using hugepage_arena::MonotonicArena;

constexpr std::size_t kObjectSize = 64;
constexpr std::size_t kObjectAlign = 64;
constexpr std::size_t kBatchSize = 1000;
constexpr std::size_t kBatchesPerRound = 100;  // 100,000 live allocs per round
constexpr std::size_t kBumpRounds = 10;        // 1,000 total timed batches
constexpr std::size_t kBumpTotalPerRound = kBatchSize * kBatchesPerRound;
constexpr std::size_t kPoolBatches = 1000;
constexpr std::size_t kPoolWarmupOps = 20000;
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

double percentile(const std::vector<double>& sorted, double p) noexcept {
  if (sorted.empty()) {
    return 0.0;
  }
  const auto idx = static_cast<std::size_t>(static_cast<double>(sorted.size() - 1) * p);
  return sorted[idx];
}

void print_header(std::string_view title) {
  std::cout << "\n=== " << title << " ===\n";
  std::cout << std::left << std::setw(34) << "Allocator" << std::right << std::setw(10)
            << "p50(c/op)" << std::setw(11) << "p50(ns/op)" << std::setw(10) << "p99(c/op)"
            << std::setw(12) << "p99.9(c/op)" << std::setw(11) << "max(c/op)" << "\n";
  std::cout << std::string(88, '-') << "\n";
}

void print_row(std::string_view name, std::vector<double>& per_op_cycles, double cyc_per_ns) {
  std::sort(per_op_cycles.begin(), per_op_cycles.end());
  const double p50 = percentile(per_op_cycles, 0.50);
  const double p99 = percentile(per_op_cycles, 0.99);
  const double p999 = percentile(per_op_cycles, 0.999);
  const double mx = per_op_cycles.back();
  const double p50_ns = p50 / cyc_per_ns;

  std::cout << std::left << std::setw(34) << name << std::right << std::fixed
            << std::setprecision(2) << std::setw(10) << p50 << std::setw(11) << p50_ns
            << std::setw(10) << p99 << std::setw(12) << p999 << std::setw(11) << mx << "\n";
}

void measure_timer_overhead(double cyc_per_ns) {
  std::vector<double> samples(kPoolBatches);
  for (std::size_t i = 0; i < 200; ++i) {
    const std::uint64_t t0 = rdtsc_start();
    const std::uint64_t t1 = rdtscp_end();
    do_not_optimize(t1 - t0);
  }
  for (std::size_t i = 0; i < kPoolBatches; ++i) {
    const std::uint64_t t0 = rdtsc_start();
    const std::uint64_t t1 = rdtscp_end();
    samples[i] = static_cast<double>(t1 - t0) / static_cast<double>(kBatchSize);
  }
  print_header("Timer floor amortized over 1,000-op batch (cycles/op)");
  print_row("empty pair / 1000 ops", samples, cyc_per_ns);
}

void bench_bump_allocators(double cyc_per_ns) {
  print_header("Scenario A: Bump alloc batch avg (64 B, align 64, 100k live x 10 rounds)");

  // Prevent glibc from returning freed heap pages back to the OS after warmup.
  mallopt(M_TRIM_THRESHOLD, -1);

  auto* raw_buf = static_cast<std::byte*>(std::aligned_alloc(4096, kBackingBytes));
  std::fill_n(raw_buf, kBackingBytes, std::byte{0});
  std::span<std::byte> backing(raw_buf, kBackingBytes);

  std::vector<double> samples;
  samples.reserve(kBumpRounds * kBatchesPerRound);

  // 1. MonotonicArena
  {
    samples.clear();
    MonotonicArena arena(backing);
    // Warmup full 100k footprint.
    for (std::size_t i = 0; i < kBumpTotalPerRound; ++i) {
      void* p = arena.allocate(kObjectSize, kObjectAlign);
      do_not_optimize(p);
    }
    arena.reset();

    for (std::size_t round = 0; round < kBumpRounds; ++round) {
      for (std::size_t b = 0; b < kBatchesPerRound; ++b) {
        const std::uint64_t t0 = rdtsc_start();
        for (std::size_t i = 0; i < kBatchSize; ++i) {
          void* p = arena.allocate(kObjectSize, kObjectAlign);
          do_not_optimize(p);
        }
        const std::uint64_t t1 = rdtscp_end();
        samples.push_back(static_cast<double>(t1 - t0) / static_cast<double>(kBatchSize));
      }
      arena.reset();
    }
    print_row("MonotonicArena::allocate", samples, cyc_per_ns);
  }

  // 2. std::pmr::monotonic_buffer_resource (same prefaulted buffer, null upstream).
  {
    samples.clear();
    {
      std::pmr::monotonic_buffer_resource warm(raw_buf, kBackingBytes,
                                               std::pmr::null_memory_resource());
      for (std::size_t i = 0; i < kBumpTotalPerRound; ++i) {
        void* p = warm.allocate(kObjectSize, kObjectAlign);
        do_not_optimize(p);
      }
    }

    for (std::size_t round = 0; round < kBumpRounds; ++round) {
      std::pmr::monotonic_buffer_resource mr(raw_buf, kBackingBytes,
                                             std::pmr::null_memory_resource());
      for (std::size_t b = 0; b < kBatchesPerRound; ++b) {
        const std::uint64_t t0 = rdtsc_start();
        for (std::size_t i = 0; i < kBatchSize; ++i) {
          void* p = mr.allocate(kObjectSize, kObjectAlign);
          do_not_optimize(p);
        }
        const std::uint64_t t1 = rdtscp_end();
        samples.push_back(static_cast<double>(t1 - t0) / static_cast<double>(kBatchSize));
      }
    }
    print_row("std::pmr::monotonic_buffer", samples, cyc_per_ns);
  }

  // 3. std::malloc(64) — warmed with all 100k live allocations touched & freed
  //    with M_TRIM_THRESHOLD=-1 so glibc retains the prefaulted heap pages.
  {
    samples.clear();
    std::vector<void*> ptrs(kBumpTotalPerRound, nullptr);
    for (std::size_t i = 0; i < kBumpTotalPerRound; ++i) {
      void* p = std::malloc(kObjectSize);
      *static_cast<volatile std::byte*>(p) = std::byte{0};
      ptrs[i] = p;
    }
    for (void* p : ptrs) {
      std::free(p);
    }

    for (std::size_t round = 0; round < kBumpRounds; ++round) {
      std::size_t out = 0;
      for (std::size_t b = 0; b < kBatchesPerRound; ++b) {
        const std::uint64_t t0 = rdtsc_start();
        for (std::size_t i = 0; i < kBatchSize; ++i) {
          void* p = std::malloc(kObjectSize);
          ptrs[out++] = p;
          do_not_optimize(p);
        }
        const std::uint64_t t1 = rdtscp_end();
        samples.push_back(static_cast<double>(t1 - t0) / static_cast<double>(kBatchSize));
      }
      for (void* p : ptrs) {
        std::free(p);
      }
    }
    print_row("std::malloc(64) [alloc only]", samples, cyc_per_ns);
  }

  std::free(raw_buf);
}

void bench_pool_churn(double cyc_per_ns) {
  print_header("Scenario B: Pool free+alloc batch avg (64 B, 1024 live, 1000x1000)");

  constexpr std::size_t kPoolBytes = kPoolSlots * kObjectSize;
  auto* raw_buf = static_cast<std::byte*>(std::aligned_alloc(4096, kPoolBytes));
  std::fill_n(raw_buf, kPoolBytes, std::byte{0});
  std::span<std::byte> backing(raw_buf, kPoolBytes);

  std::vector<double> samples(kPoolBatches);

  // 1. FixedBlockPool (index API)
  {
    FixedBlockPool pool(backing, kObjectSize, kObjectAlign);
    std::array<std::uint32_t, kLiveWindow> live{};
    for (std::size_t i = 0; i < kLiveWindow; ++i) {
      live[i] = pool.allocate_index();
    }
    for (std::size_t i = 0; i < kPoolWarmupOps; ++i) {
      const std::size_t slot = i % kLiveWindow;
      pool.deallocate_index(live[slot]);
      live[slot] = pool.allocate_index();
      do_not_optimize(live[slot]);
    }
    std::size_t cursor = 0;
    for (std::size_t b = 0; b < kPoolBatches; ++b) {
      const std::uint64_t t0 = rdtsc_start();
      for (std::size_t i = 0; i < kBatchSize; ++i) {
        const std::size_t slot = cursor++ % kLiveWindow;
        pool.deallocate_index(live[slot]);
        const std::uint32_t idx = pool.allocate_index();
        live[slot] = idx;
        do_not_optimize(idx);
      }
      const std::uint64_t t1 = rdtscp_end();
      samples[b] = static_cast<double>(t1 - t0) / static_cast<double>(kBatchSize);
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
    for (std::size_t i = 0; i < kPoolWarmupOps; ++i) {
      const std::size_t slot = i % kLiveWindow;
      pool.deallocate(live[slot]);
      live[slot] = pool.allocate();
      do_not_optimize(live[slot]);
    }
    std::size_t cursor = 0;
    for (std::size_t b = 0; b < kPoolBatches; ++b) {
      const std::uint64_t t0 = rdtsc_start();
      for (std::size_t i = 0; i < kBatchSize; ++i) {
        const std::size_t slot = cursor++ % kLiveWindow;
        pool.deallocate(live[slot]);
        void* p = pool.allocate();
        live[slot] = p;
        do_not_optimize(p);
      }
      const std::uint64_t t1 = rdtscp_end();
      samples[b] = static_cast<double>(t1 - t0) / static_cast<double>(kBatchSize);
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
    for (std::size_t i = 0; i < kPoolWarmupOps; ++i) {
      const std::size_t slot = i % kLiveWindow;
      pool.deallocate(live[slot], kObjectSize, kObjectAlign);
      live[slot] = pool.allocate(kObjectSize, kObjectAlign);
      do_not_optimize(live[slot]);
    }
    std::size_t cursor = 0;
    for (std::size_t b = 0; b < kPoolBatches; ++b) {
      const std::uint64_t t0 = rdtsc_start();
      for (std::size_t i = 0; i < kBatchSize; ++i) {
        const std::size_t slot = cursor++ % kLiveWindow;
        pool.deallocate(live[slot], kObjectSize, kObjectAlign);
        void* p = pool.allocate(kObjectSize, kObjectAlign);
        live[slot] = p;
        do_not_optimize(p);
      }
      const std::uint64_t t1 = rdtscp_end();
      samples[b] = static_cast<double>(t1 - t0) / static_cast<double>(kBatchSize);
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
    for (std::size_t i = 0; i < kPoolWarmupOps; ++i) {
      const std::size_t slot = i % kLiveWindow;
      std::free(live[slot]);
      live[slot] = std::malloc(kObjectSize);
      do_not_optimize(live[slot]);
    }
    std::size_t cursor = 0;
    for (std::size_t b = 0; b < kPoolBatches; ++b) {
      const std::uint64_t t0 = rdtsc_start();
      for (std::size_t i = 0; i < kBatchSize; ++i) {
        const std::size_t slot = cursor++ % kLiveWindow;
        std::free(live[slot]);
        void* p = std::malloc(kObjectSize);
        live[slot] = p;
        do_not_optimize(p);
      }
      const std::uint64_t t1 = rdtscp_end();
      samples[b] = static_cast<double>(t1 - t0) / static_cast<double>(kBatchSize);
    }
    for (void* p : live) {
      std::free(p);
    }
    print_row("std::free + std::malloc(64)", samples, cyc_per_ns);
  }

  std::free(raw_buf);
}

}  // namespace

int main() {
  std::cout << "Running on logical CPU: " << sched_getcpu() << "\n";
  const double cyc_per_ns = calibrate_cycles_per_ns();
  std::cout << "Calibrated TSC rate: " << std::fixed << std::setprecision(3) << cyc_per_ns
            << " cycles/ns (" << (cyc_per_ns * 1000.0) << " MHz)\n";
  std::cout << "NOTE: percentiles are per-op averages of 1,000-op batches (not single calls).\n";

  measure_timer_overhead(cyc_per_ns);
  bench_bump_allocators(cyc_per_ns);
  bench_pool_churn(cyc_per_ns);
  return 0;
}
