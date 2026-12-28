# Documentation Index

Documentation mirrors the repository layout so every component's walkthrough sits right next to the design and roadmap.

---

## Project-Level Docs
- [architecture.md](architecture.md) — system architecture, locked design decisions (#1–#8, C++20), downstream consumer notes, risks, and primary references.
- [roadmap.md](roadmap.md) — phase-by-phase checklist tracker (Phases 0–6).
- [hardening.md](hardening.md) — compiler flags, Debug/Release/ASan+UBSan results, `MAP_HUGETLB` sanitizer limitations (incl. shadow-memory fault discovery), and `gdb`/`objdump` commands.
- [benchmarking.md](benchmarking.md) — Phase 6 methodology, allocator overhead vs `malloc`/`std::pmr::*`, 64 KiB -> 64 MiB HugeTLB sweep, and `perf stat` hardware counters.
- [resume.md](resume.md) — resume headline, verified bullet points, and GitHub About text.

## Code Walkthroughs (Interview Reference)

### `include/`
- [include/hugepage_arena.md](include/hugepage_arena.md) — line-by-line walkthrough of `include/hugepage_arena/hugepage_arena.hpp`.
- [include/slice.md](include/slice.md) — line-by-line walkthrough of `include/hugepage_arena/slice.hpp`.
- [include/monotonic_arena.md](include/monotonic_arena.md) — line-by-line walkthrough of `include/hugepage_arena/monotonic_arena.hpp`.
- [include/fixed_block_pool.md](include/fixed_block_pool.md) — docs for `include/hugepage_arena/fixed_block_pool.hpp`.

### `src/`
- [src/hugepage_arena.md](src/hugepage_arena.md) — line-by-line walkthrough of `src/hugepage_arena.cpp`.

### `tests/`
- [tests/test_hugepage_arena.md](tests/test_hugepage_arena.md) — walkthrough of `tests/test_hugepage_arena.cpp` (harness, `/proc/self/smaps`, `getrusage` minor faults, all 10 tests).
- [tests/test_monotonic_arena.md](tests/test_monotonic_arena.md) — docs for `tests/test_monotonic_arena.cpp` (all 7 tests, strict flags, zero-syscall proof).
- [tests/test_fixed_block_pool.md](tests/test_fixed_block_pool.md) — docs for `tests/test_fixed_block_pool.cpp` (all 8 tests, exception rollback, `fork()` abort checks).
- [tests/test_integration.md](tests/test_integration.md) — docs for `tests/test_integration.cpp` (shared sliced, separate arenas, market-data cycle, pressure/recovery).
