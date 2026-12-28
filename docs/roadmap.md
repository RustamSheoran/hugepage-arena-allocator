# Roadmap — `hugepage-arena-allocator`

Quick checklist tracker for building the repository from start to finish. Full technical details live in [architecture.md](architecture.md).

---

## Phase 0 — Research & Decisions *(Done)*
- [x] Inspect host hugepage config (`2048kB` & `1048576kB` supported, `HugePages_Total: 0`)
- [x] Lock design decisions #1–#8 in [architecture.md](architecture.md)
- [x] Lock language standard (**C++20**)
- [ ] Read primary docs (`hugetlbpage.html`, `mmap(2)`, `munmap(2)`, `proc(5)`)
- [ ] Record CPU cache & dTLB topology (`lscpu`, `getconf -a | grep CACHE`)

## Phase 1 — `HugePageArena` *(Done)*
- [x] Create `CMakeLists.txt` (C++20, `-Wall -Wextra -Wpedantic -Wconversion -Wshadow`)
- [x] Configure `.clang-format` (Google style, C++20, 100-col, `SeparateDefinitionBlocks: Always`) & `.clangd` (`-std=c++20`)
- [x] Design `include/hugepage_arena/hugepage_arena.hpp` (no `<sys/mman.h>` leakage) — walkthrough: [include/hugepage_arena.md](include/hugepage_arena.md)
- [x] Implement `src/hugepage_arena.cpp` — walkthrough: [src/hugepage_arena.md](src/hugepage_arena.md):
  - [x] Input validation (non-zero, power-of-two page size, strict multiple of page size)
  - [x] Sysfs check (`/sys/kernel/mm/hugepages/hugepages-<N>kB`) + `MAP_HUGE_*` shift
  - [x] `mmap` with `StrictHugeTLB` vs `FallbackToRegularPages` (never silent)
  - [x] Explicit prefault (`None` / `TouchPages` / `ZeroFill`) with compiler-safe touch
  - [x] Move-only RAII lifecycle (`munmap` exact `ptr_` and `mapped_size_`)
- [x] Write `tests/test_hugepage_arena.cpp` (verified in both `HugePages_Total=0` and `HugePages_Total=4` states) — walkthrough: [tests/test_hugepage_arena.md](tests/test_hugepage_arena.md):
  - [x] Invalid inputs & unaligned sizes rejected
  - [x] `StrictHugeTLB` fails cleanly with `ENOMEM` when `HugePages_Total=0`
  - [x] `FallbackToRegularPages` succeeds and reports `is_huge_page() == false` (or `true` when huge pages are available)
  - [x] Move-construct / move-assign (no leak) / self-move / 1,000x create-destroy loop
  - [x] Run real 2 MiB test (`sudo sysctl vm.nr_hugepages=4`): verified `/proc/self/smaps` shows `KernelPageSize: 2048 kB` and `VmFlags` contains `ht`
  - [x] Verify `ru_minflt` drop with `TouchPages` & `ZeroFill` vs `None` (`512 -> 0` on 4 KiB; `1 -> 0` on 2 MiB HugeTLB)
- [x] Senior code review & fixes

## Phase 2 — `MonotonicArena` + Aligned Slicing *(Done)*
- [x] Design & implement aligned slicing helper `include/hugepage_arena/slice.hpp` (parameterized alignment: 64 B default, 128 B supported)
- [x] Implement header-only `include/hugepage_arena/monotonic_arena.hpp` over `std::span<std::byte>`
- [x] Overflow-safe alignment math (`std::has_single_bit`, subtraction-based remaining check)
- [x] `allocate(0, align)` returns `nullptr`; `reset()` is O(1)
- [x] Write `tests/test_monotonic_arena.cpp` (7/7 passing with `-Wsign-conversion`: alignments 1..4096+, `SIZE_MAX` overflow, zero-size, exact-fit exhaustion, misaligned base, reset, `slice_aligned`)
- [x] Prove zero syscalls during `allocate()` / `reset()` (verified via `g++ -O2 -S`: zero `call`/`syscall` instructions; `reset()` compiles to `movq $0, 16(%rdi); ret`)
- [x] Senior code review & fixes

## Phase 3 — `FixedBlockPool` *(Done)*
- [x] Implement header-only `include/hugepage_arena/fixed_block_pool.hpp` over `std::span<std::byte>`
- [x] Intrusive `uint32_t` index free list + lazy high-water mark init (`std::memcpy` links, no strict-aliasing UB)
- [x] Expose index API (`allocate_index`, `deallocate_index`, `at`) for `itch-xsk` compatibility
- [x] Enforce minimum block size (`>= sizeof(uint32_t)`) and stride alignment
- [x] Debug-only bounds, alignment, and double-free validation; Release zero-overhead
- [x] Optional thin typed wrapper (`create<T>` / `destroy`, exception-safe and `-fno-exceptions` compatible)
- [x] Write `tests/test_fixed_block_pool.cpp` (8/8 passing with `-Wsign-conversion`, including `fork()` abort checks)
- [x] Senior code review & fixes

## Phase 4 — Integration *(Done)*
- [x] Shared single `HugePageArena` sliced across `MonotonicArena` + `FixedBlockPool` (64 B & 128 B aligned slices)
- [x] Separate `HugePageArena` instances for each allocator
- [x] Simulate market-data processing cycle (1,000 cycles, per-cycle scratch resets + persistent 64 B `OrderNode` churn by 32-bit index)
- [x] Verify boundaries, independent resets, pressure/exhaustion, clean teardown (`tests/test_integration.cpp`, 4/4 passing on real HugeTLB 2048 KiB)

## Phase 5 — Correctness & Hardening *(Done)*
- [x] Zero warnings under `-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow` across all targets
- [x] Verify Debug and Release (`-O3 -DNDEBUG`) test runs (`integration` drops `1.26 s -> 0.00 s`)
- [x] Add `HUGEPAGE_ARENA_ENABLE_SANITIZERS` CMake option; run all 4 suites under ASan + UBSan (`build-asan/`)
- [x] Document sanitizer & Valgrind limitations on `MAP_HUGETLB` mappings (incl. ASan shadow-memory fault finding `none=65 touch=63 zero=0`) in [hardening.md](hardening.md)
- [x] Verify `gdb` & `objdump` tooling commands documented in [hardening.md](hardening.md)

## Phase 6 — Benchmarking (`docs/benchmarking.md`) *(Done)*
- [x] Record CPU, cache/dTLB topology, kernel, compiler flags, governor, `/proc/meminfo`
- [x] Allocator overhead (ordinary memory, pinned to core 3): vs `malloc`/`free` and `std::pmr::*` (`benchmarks/benchmark_allocations.cpp`)
- [x] Page-size / TLB sweep (same workload): 4 KiB (`MADV_NOHUGEPAGE`) vs 2 MiB HugeTLB across 64 KiB -> 64 MiB (`benchmarks/benchmark_tlb.cpp`)
- [x] Report p50, p99, p99.9, p99.99, max, cache-cold latency, `dTLB-load-misses`, `minor-faults`, `LLC-load-misses` via `perf stat`
- [x] Separate cold-start/prefault timing from steady-state hot path
- [x] Document honest conclusions in [benchmarking.md](benchmarking.md) (no speculative Phase 7 optimizations needed)
