#include <sched.h>
#include <sys/mman.h>
#include <time.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "hugepage_arena/hugepage_arena.hpp"

namespace {

using hugepage_arena::DefaultHugePageSize;
using hugepage_arena::FallbackPolicy;
using hugepage_arena::HugePageArena;
using hugepage_arena::PrefaultPolicy;

constexpr std::size_t kNodeBytes = 64;  // One cache line (matches OrderNode in itch-xsk)
constexpr std::size_t kWarmupHops = 20000;
constexpr std::size_t kDefaultHops = 5'000'000;

struct ChaseNode {
  std::uint32_t next;
  std::byte padding[kNodeBytes - sizeof(std::uint32_t)];
};
static_assert(sizeof(ChaseNode) == kNodeBytes);

inline std::uint64_t monotonic_raw_ns() noexcept {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
  return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
         static_cast<std::uint64_t>(ts.tv_nsec);
}

template <typename T>
inline void do_not_optimize(const T& value) noexcept {
  asm volatile("" : : "r,m"(value) : "memory");
}

struct Mapping {
  std::byte* ptr = nullptr;
  std::size_t mapped_bytes = 0;
  HugePageArena huge_owner{};
  bool is_huge = false;

  ~Mapping() {
    if (!is_huge && ptr != nullptr) {
      munmap(ptr, mapped_bytes);
    }
  }
};

std::size_t round_up(std::size_t value, std::size_t multiple) noexcept {
  const std::size_t rem = value % multiple;
  return (rem == 0) ? value : (value + (multiple - rem));
}

bool make_mapping(Mapping& out, std::size_t working_bytes, bool use_hugetlb) {
  const std::size_t mapped =
      use_hugetlb ? round_up(working_bytes, DefaultHugePageSize) : round_up(working_bytes, 4096);

  if (use_hugetlb) {
    auto res = HugePageArena::create({
        .size_bytes = mapped,
        .huge_page_size = DefaultHugePageSize,
        .fallback = FallbackPolicy::StrictHugeTLB,
        .prefault = PrefaultPolicy::TouchPages,
    });
    if (!res || !res.arena) {
      std::cerr << "HugeTLB mmap failed for " << (mapped / 1024)
                << " KiB (errno=" << res.error.sys_errno << ")\n";
      return false;
    }
    out.huge_owner = std::move(res.arena);
    out.ptr = out.huge_owner.data();
    out.mapped_bytes = out.huge_owner.size();
    out.is_huge = true;
    return true;
  }

  void* raw = mmap(nullptr, mapped, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (raw == MAP_FAILED) {
    std::cerr << "Regular 4 KiB mmap failed\n";
    return false;
  }
  // Prevent Transparent Huge Pages from confounding the 4 KiB baseline.
  madvise(raw, mapped, MADV_NOHUGEPAGE);

  volatile std::byte* p = static_cast<std::byte*>(raw);
  for (std::size_t offset = 0; offset < mapped; offset += 4096) {
    p[offset] = std::byte{0};
  }

  out.ptr = static_cast<std::byte*>(raw);
  out.mapped_bytes = mapped;
  out.is_huge = false;
  return true;
}

void build_random_cycle(ChaseNode* nodes, std::size_t count) {
  std::vector<std::uint32_t> order(count);
  std::iota(order.begin(), order.end(), 0U);

  std::mt19937_64 rng(0xC0FFEE12345678ULL);
  std::shuffle(order.begin() + 1, order.end(), rng);

  for (std::size_t i = 0; i + 1 < count; ++i) {
    nodes[order[i]].next = order[i + 1];
  }
  nodes[order[count - 1]].next = order[0];
}

double run_chase(std::size_t working_bytes, bool use_hugetlb, std::size_t hops, bool quiet) {
  Mapping map;
  if (!make_mapping(map, working_bytes, use_hugetlb)) {
    return -1.0;
  }

  const std::size_t count = working_bytes / kNodeBytes;
  auto* nodes = reinterpret_cast<ChaseNode*>(map.ptr);
  build_random_cycle(nodes, count);

  std::uint32_t idx = 0;
  for (std::size_t i = 0; i < kWarmupHops; ++i) {
    idx = nodes[idx].next;
  }
  do_not_optimize(idx);

  const std::uint64_t t0 = monotonic_raw_ns();
  for (std::size_t i = 0; i < hops; ++i) {
    idx = nodes[idx].next;
  }
  const std::uint64_t t1 = monotonic_raw_ns();
  do_not_optimize(idx);

  const double ns_per_hop = static_cast<double>(t1 - t0) / static_cast<double>(hops);
  if (!quiet) {
    std::cout << (use_hugetlb ? "hugetlb-2MiB" : "regular-4KiB")
              << " size=" << (working_bytes / 1024) << "KiB"
              << " hops=" << hops << " ns/hop=" << std::fixed << std::setprecision(2) << ns_per_hop
              << "\n";
  }
  return ns_per_hop;
}

std::string_view arg_value(int argc, char** argv, std::string_view prefix) {
  for (int i = 1; i < argc; ++i) {
    std::string_view s(argv[i]);
    if (s.rfind(prefix, 0) == 0) {
      return s.substr(prefix.size());
    }
  }
  return {};
}

}  // namespace

int main(int argc, char** argv) {
  const std::string_view mode = arg_value(argc, argv, "--mode=");
  const std::string_view size_kb_str = arg_value(argc, argv, "--size-kb=");
  const std::string_view hops_str = arg_value(argc, argv, "--hops=");

  const std::size_t hops = hops_str.empty()
                               ? kDefaultHops
                               : static_cast<std::size_t>(std::stoull(std::string(hops_str)));

  if (!mode.empty() && mode != "sweep") {
    const std::size_t kb = size_kb_str.empty()
                               ? (32ULL * 1024ULL)
                               : static_cast<std::size_t>(std::stoull(std::string(size_kb_str)));
    const bool use_hugetlb = (mode == "hugetlb");
    const double ns = run_chase(kb * 1024ULL, use_hugetlb, hops, false);
    return (ns >= 0.0) ? 0 : 1;
  }

  std::cout << "Running on logical CPU: " << sched_getcpu() << "\n";
  std::cout << "Workload: randomized single-cycle 64B pointer-chase (" << hops << " hops)\n";
  std::cout << "4 KiB baseline uses MADV_NOHUGEPAGE to prevent THP confounding.\n\n";

  constexpr std::size_t kSizesKiB[] = {
      64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768, 65536,
  };

  std::cout << std::right << std::setw(10) << "Size(KiB)" << std::setw(14) << "4KiB (ns/hop)"
            << std::setw(16) << "2MiB (ns/hop)" << std::setw(14) << "Speedup" << "\n";
  std::cout << std::string(54, '-') << "\n";

  for (std::size_t kb : kSizesKiB) {
    const double ns_4k = run_chase(kb * 1024ULL, false, hops, true);
    const double ns_2m = run_chase(kb * 1024ULL, true, hops, true);
    if (ns_4k < 0.0 || ns_2m < 0.0) {
      return 1;
    }
    const double speedup = ns_4k / ns_2m;
    std::cout << std::right << std::setw(10) << kb << std::setw(14) << std::fixed
              << std::setprecision(2) << ns_4k << std::setw(16) << ns_2m << std::setw(13) << speedup
              << "x\n";
  }

  return 0;
}
