# hugepage-arena-allocator

Deterministic C++20 memory allocator library for Linux x86-64 backed by explicit HugeTLB pages (`MAP_HUGETLB`).

Built for low-latency systems where predictable memory behavior, explicit OS backing guarantees, zero steady-state syscalls, and measurable hardware behavior matter more than general-purpose flexibility.

---

## Architecture

```text
+-------------------------------------------------------------------------+
|                        Linux HugeTLB Subsystem                          |
|                    (mmap / munmap, MAP_HUGETLB)                         |
+------------------------------------+------------------------------------+
                                     |
                                     v
+-------------------------------------------------------------------------+
|                             HugePageArena                               |
|        (owns mapping lifecycle, page size, fallback & prefault)         |
+------------------------------------+------------------------------------+
                                     |
                     non-owning std::span<std::byte>
                                     |
                   +-----------------+-----------------+
                   |                                   |
                   v                                   v
+-----------------------------------+ +-----------------------------------+
|           MonotonicArena          | |          FixedBlockPool           |
|   (O(1) bump alloc, O(1) reset)   | |  (intrusive uint32_t free list)   |
+-----------------------------------+ +-----------------------------------+
```

`MonotonicArena` and `FixedBlockPool` do **not** depend on `HugePageArena`. They accept any caller-owned `std::span<std::byte>`, which allows:

- Running full AddressSanitizer / UndefinedBehaviorSanitizer tests on ordinary heap buffers.
- Sharing a single `HugePageArena` via aligned slices or isolating allocators on separate arenas.
- Reusing the allocator layers over `MAP_SHARED` IPC mappings in downstream systems without modifying the core library.

---

## Components

| Component | Role | Status |
|---|---|---|
| `HugePageArena` | Move-only RAII wrapper over `mmap`/`munmap` with explicit `MAP_HUGETLB` selection, strict fallback policy, and deterministic prefaulting | **Implemented & verified** |
| `MonotonicArena` + `slice_aligned` | O(1) overflow-safe bump allocator and cache-line-aligned region slicer over `std::span<std::byte>` | **Implemented & verified** |
| `FixedBlockPool` | O(1) intrusive `uint32_t`-index fixed-size pool with lazy high-water-mark initialization | **Implemented & verified** |
| Integration & hardening | Shared/separate arena integration, Debug/Release (`-O3`), ASan/UBSan, `MAP_HUGETLB` diagnostics | **Implemented & verified** |
| Benchmarks | Reproducible comparisons vs `malloc`/`free`, `std::pmr::*`, and 4 KiB vs 2 MiB dTLB sweeps | **Implemented & verified** |

---

## Key Design Decisions

| Decision | Choice | Rationale |
|---|---|---|
| Error handling | Static factory + `CreateResult` (`ArenaErrorCode` + `errno`) | Works with `-fno-exceptions`; preserves exact Linux `errno` (`ENOMEM`, `EINVAL`) |
| Size alignment | Reject sizes not divisible by `huge_page_size` | Strict huge-page memory budgets; no silent 2 MiB / 1 GiB rounding |
| Fallback policy | Explicit `StrictHugeTLB` (default) vs `FallbackToRegularPages` | Never silently treats 4 KiB pages as huge pages |
| Prefault policy | Explicit `TouchPages` (default), `ZeroFill`, or `None` | Moves first-touch minor page faults from hot path to startup |
| Pool free list | Intrusive `uint32_t` index + lazy high-water mark | 4-byte minimum block size, relocatable offsets, O(1) startup |
| Standard | C++20 | Uses `<bit>` and `std::span<std::byte>`; zero OS header leakage in public headers |

Full rationale and trade-offs: [docs/architecture.md](docs/architecture.md).

---

## Build & Test

**Requirements:** Linux x86-64, CMake >= 3.20, C++20 compiler (tested with GCC 16.2.1 on Linux 7.3.10).

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

To verify real 2 MiB HugeTLB backing against `/proc/self/smaps`:

```bash
sudo sysctl vm.nr_hugepages=4
./build/test_hugepage_arena
sudo sysctl vm.nr_hugepages=0
```

> **Note:** `strict_hugetlb_fails_when_unavailable` passes when `vm.nr_hugepages=0` (and skips when huge pages are available); `real_hugetlb_smaps` does the reverse.

---

## Usage

```cpp
#include <cstddef>
#include <span>
#include <utility>

#include "hugepage_arena/hugepage_arena.hpp"

int main() {
  hugepage_arena::CreateOptions opts{
      .size_bytes = 4ULL * 1024ULL * 1024ULL,  // 4 MiB (multiple of 2 MiB)
      .huge_page_size = hugepage_arena::DefaultHugePageSize,
      .fallback = hugepage_arena::FallbackPolicy::StrictHugeTLB,
      .prefault = hugepage_arena::PrefaultPolicy::TouchPages,
  };

  auto result = hugepage_arena::HugePageArena::create(opts);
  if (!result) {
    // Inspect result.error.code and result.error.sys_errno
    return 1;
  }

  hugepage_arena::HugePageArena arena = std::move(result.arena);
  std::span<std::byte> region = arena.bytes();
  (void)region;
  // ~HugePageArena() automatically calls munmap(data, size)
}
```

---

## Verified Kernel Behavior (`HugePageArena`)

Minor page-fault counts (`getrusage` `ru_minflt`, 2 MiB mapping touched every 4 KiB) and `/proc/self/smaps` verification (`KernelPageSize: 2048 kB`, `VmFlags: ht`) are recorded in [docs/tests/test_hugepage_arena.md](docs/tests/test_hugepage_arena.md#4-real-measured-results-both-host-states-verified).

---

## Benchmark Highlights

Measured on `Intel(R) Core(TM) i5-4430` (Haswell, no HT, 6 MiB L3), pinned to core `3`, `-O3 -DNDEBUG`. Allocation percentiles are **per-op averages of 1,000-op batches** (`0.05 c/op` timer floor), not single calls. Full tables & methodology: [docs/benchmarking.md](docs/benchmarking.md).

| Workload | Result | Takeaway |
|---|---|---|
| `MonotonicArena::allocate` (64 B, 100k live) | **1.58 c/op** p50 (0.53 ns) | vs. `pmr::monotonic_buffer` (`8.45 c/op`), prefaulted `malloc(64)` (`45.07 c/op`) |
| `FixedBlockPool` free+alloc (64 B, 1,024 live) | **6.61 c/op** ptr, 13.63 c/op index | vs. `malloc`/`free` (`22.67 c/op`), `pmr::unsynchronized_pool` (`130.06 c/op`) |
| 64 KiB pointer-chase (5M-hop sweep) | `4.28` vs `4.36 ns/hop` (**0.98x**) | Fits in L1 dTLB - HugeTLB gives no win |
| **4 MiB pointer-chase (`perf stat`, 10M hops)** | `45.70` vs **`21.39 ns/hop`** (**2.14x**) | Same run: **42.8x** fewer dTLB misses (`66,322 -> 1,551`), **3.38x** fewer LLC misses (`4.12M -> 1.22M`) *(5M-hop sweep: 2.60x)* |
| **32 MiB pointer-chase (`perf stat`, 10M hops)** | `93.70` vs **`85.24 ns/hop`** (**-8.46 ns/hop**) | Same run: `8,793,669` -> **`1,418`** dTLB misses (**6,201x**, `64.7% -> 0.01%`); LLC identical (`10.04M` vs `10.05M`) |

---

## Repository Structure

```text
hugepage-arena-allocator/
|-- include/
|   `-- hugepage_arena/
|       |-- fixed_block_pool.hpp
|       |-- hugepage_arena.hpp
|       |-- monotonic_arena.hpp
|       `-- slice.hpp
|-- src/
|   `-- hugepage_arena.cpp
|-- tests/
|   |-- test_fixed_block_pool.cpp
|   |-- test_hugepage_arena.cpp
|   |-- test_integration.cpp
|   `-- test_monotonic_arena.cpp
|-- benchmarks/
|   |-- benchmark_allocations.cpp
|   `-- benchmark_tlb.cpp
|-- docs/
|   |-- README.md
|   |-- architecture.md
|   |-- benchmarking.md
|   |-- hardening.md
|   |-- include/
|   |   |-- fixed_block_pool.md
|   |   |-- hugepage_arena.md
|   |   |-- monotonic_arena.md
|   |   `-- slice.md
|   |-- src/
|   |   `-- hugepage_arena.md
|   `-- tests/
|       |-- test_fixed_block_pool.md
|       |-- test_hugepage_arena.md
|       |-- test_integration.md
|       `-- test_monotonic_arena.md
|-- CMakeLists.txt
|-- LICENSE
|-- .clang-format
`-- .clangd
```

---

## Documentation

- [docs/README.md](docs/README.md) - full documentation index and line-by-line code walkthroughs
- [docs/architecture.md](docs/architecture.md) - architecture, decisions log, risks, and primary references
- [docs/hardening.md](docs/hardening.md) - compiler flags, Debug/Release/ASan+UBSan results, `gdb`/`objdump` commands
- [docs/benchmarking.md](docs/benchmarking.md) - methodology, full benchmark tables, and `perf stat` counters

## Primary References

- [Linux Kernel HugeTLB Admin Guide](https://www.kernel.org/doc/html/latest/admin-guide/mm/hugetlbpage.html)
- Linux man pages: `mmap(2)`, `munmap(2)`, `getrusage(2)`, `proc(5)`
- [C++ `std::align` reference](https://en.cppreference.com/w/cpp/memory/align)

## License

MIT License - see [LICENSE](LICENSE).
