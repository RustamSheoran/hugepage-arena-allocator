# Documentation Index

Documentation mirrors the repository layout so design rationale, line-by-line walkthroughs, benchmarks, and interview prep stay easy to navigate.

---

## Recommended Reading Order (Zero → Interview-Ready)

1. **[../README.md](../README.md)** *(3 min)* — big picture, architecture diagram, and headline benchmark numbers.
2. **[architecture.md](architecture.md)** *(10 min)* — *why* the system is split this way and Decisions #1–#8.
3. **[include/hugepage_arena.md](include/hugepage_arena.md)** *(10 min)* — move-only RAII header, policies, and error model.
4. **[src/hugepage_arena.md](src/hugepage_arena.md)** *(15 min)* — `mmap`, `MAP_HUGE_SHIFT`, explicit fallback, and prefaulting.
5. **[tests/test_hugepage_arena.md](tests/test_hugepage_arena.md)** *(8 min)* — `/proc/self/smaps` and the `512 → 1 → 0` minor-fault proof.
6. **[include/slice.md](include/slice.md)** *(5 min)* — overflow-safe `align_padding()` and `slice_aligned()`.
7. **[include/monotonic_arena.md](include/monotonic_arena.md)** *(8 min)* — bump allocator + verified 2-instruction `reset()` assembly.
8. **[tests/test_monotonic_arena.md](tests/test_monotonic_arena.md)** *(5 min)* — alignment, overflow, and reset checks.
9. **[include/fixed_block_pool.md](include/fixed_block_pool.md)** *(12 min)* — intrusive `uint32_t` index free list, `std::memcpy` safety, typed helpers.
10. **[tests/test_fixed_block_pool.md](tests/test_fixed_block_pool.md)** & **[tests/test_integration.md](tests/test_integration.md)** *(10 min)* — `fork()` abort checks, exception rollback, and market-data cycle sim.
11. **[hardening.md](hardening.md)** *(8 min)* — `-O3` vs `-Ofast`, ASan 63 shadow-memory faults, `gdb`/`objdump`.
12. **[benchmarking.md](benchmarking.md)** *(10 min)* — allocator overhead, 4 KiB vs 2 MiB sweep, and `perf stat` counters.
13. **[interview-prep.md](interview-prep.md)** *(15 min)* — 6 basic + 12 hard HFT questions and the 20-minute blank-editor drill.

*(Total: ~2 hours focused reading. Keep [resume.md](resume.md) handy when updating your CV.)*

---

## Core Documentation
- [architecture.md](architecture.md) — system architecture, locked design decisions (#1–#8, C++20), downstream consumer notes, risks, and primary references.
- [hardening.md](hardening.md) — compiler flags (`-O3` vs `-Ofast`, `-Wsign-conversion`), Debug/Release/ASan+UBSan results, `MAP_HUGETLB` sanitizer limitations (incl. ASan shadow-memory faults), and `gdb`/`objdump` commands.
- [benchmarking.md](benchmarking.md) — methodology, allocator overhead vs `malloc`/`std::pmr::*`, 64 KiB → 64 MiB HugeTLB sweep, and `perf stat` hardware counters.
- [interview-prep.md](interview-prep.md) — 6 screening questions, 12 hard HFT curveball questions, and a 20-minute blank-editor self-test.
- [resume.md](resume.md) — Google XYZ resume bullets and GitHub About text.

## Code Walkthroughs

### `include/`
- [include/hugepage_arena.md](include/hugepage_arena.md) — `include/hugepage_arena/hugepage_arena.hpp`
- [include/slice.md](include/slice.md) — `include/hugepage_arena/slice.hpp`
- [include/monotonic_arena.md](include/monotonic_arena.md) — `include/hugepage_arena/monotonic_arena.hpp`
- [include/fixed_block_pool.md](include/fixed_block_pool.md) — `include/hugepage_arena/fixed_block_pool.hpp`

### `src/`
- [src/hugepage_arena.md](src/hugepage_arena.md) — `src/hugepage_arena.cpp`

### `tests/`
- [tests/test_hugepage_arena.md](tests/test_hugepage_arena.md) — `tests/test_hugepage_arena.cpp` (10 tests, `/proc/self/smaps`, `getrusage` minor faults)
- [tests/test_monotonic_arena.md](tests/test_monotonic_arena.md) — `tests/test_monotonic_arena.cpp` (7 tests, zero-syscall assembly proof)
- [tests/test_fixed_block_pool.md](tests/test_fixed_block_pool.md) — `tests/test_fixed_block_pool.cpp` (8 tests, exception rollback, `fork()` abort checks)
- [tests/test_integration.md](tests/test_integration.md) — `tests/test_integration.cpp` (4 tests, shared sliced & separate arenas, market-data cycle)
