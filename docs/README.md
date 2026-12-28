# Documentation Index

Documentation mirrors the repository layout so design rationale, line-by-line walkthroughs, benchmarks, and interview prep stay easy to navigate.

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
