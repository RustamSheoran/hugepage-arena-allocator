# hugepage-arena-allocator

Deterministic C++20 memory allocator library for Linux x86-64 backed by explicit HugeTLB pages (`MAP_HUGETLB`).

> **Status:** Early development — **Phase 1 (`HugePageArena`) in progress**.  
> `MonotonicArena`, `FixedBlockPool`, tests, and benchmarks are not implemented yet.

---

## Architecture (Planned)

```text
Linux HugeTLB subsystem
          |
          v
    HugePageArena          (owns mmap/munmap lifecycle, page size, fallback & prefault policies)
          |
          |  exposes non-owning std::span<std::byte>
          |
   +------+------+
   |             |
   v             v
MonotonicArena  FixedBlockPool   (decoupled policy layers over caller-supplied memory)
```

`MonotonicArena` and `FixedBlockPool` do not depend on `HugePageArena`. They accept any caller-owned `std::span<std::byte>`, allowing sanitizer testing on heap buffers and reuse over shared-memory (`MAP_SHARED`) regions later.

---

## What Is Built So Far

- **Phase 0 — Design & Architecture (Done)**
  - Architecture blueprint and locked design decisions in [docs/architecture.md](docs/architecture.md).
  - Phase-by-phase checklist in [docs/roadmap.md](docs/roadmap.md).
- **Phase 1 — `HugePageArena` (In Progress)**
  - [CMakeLists.txt](CMakeLists.txt) — C++20 static library (`hugepage_arena` / `hugepage_arena::hugepage_arena`) with strict warnings (`-Wall -Wextra -Wpedantic -Wconversion -Wshadow`) and `compile_commands.json` export.
  - [.clang-format](.clang-format) (Google style, C++20, 100-column limit) and [.clangd](.clangd) (`-std=c++20`).
  - [include/hugepage_arena/hugepage_arena.hpp](include/hugepage_arena/hugepage_arena.hpp) — public interface (no `<sys/mman.h>` leakage), policy enums (`FallbackPolicy`, `PrefaultPolicy`), explicit error reporting (`ArenaError` + `sys_errno`, no exceptions), `CreateOptions`, `CreateResult`, and move-only RAII `HugePageArena`.
  - [src/hugepage_arena.cpp](src/hugepage_arena.cpp) — complete implementation: input validation, `/sys/kernel/mm/hugepages` sysfs check, `MAP_HUGE_SHIFT` encoding, `mmap` with `StrictHugeTLB` vs explicit `FallbackToRegularPages`, `TouchPages`/`ZeroFill`/`None` prefaulting, and move-only RAII `munmap` lifecycle.
  - [tests/test_hugepage_arena.cpp](tests/test_hugepage_arena.cpp) — 10 tests covering validation, strict `ENOMEM` failure, explicit fallback, alignment, move semantics, self-move, repeated create/destroy, `getrusage` minor-fault prefault verification (`512 -> 0`), and `/proc/self/smaps` HugeTLB verification.
  - Line-by-line walkthroughs in [docs/include/hugepage_arena.md](docs/include/hugepage_arena.md), [docs/src/hugepage_arena.md](docs/src/hugepage_arena.md), and [docs/tests/test_hugepage_arena.md](docs/tests/test_hugepage_arena.md).

### Not Yet Implemented
- Running `test_real_hugetlb_smaps` against reserved 2 MiB HugeTLB pages (`sudo sysctl vm.nr_hugepages=4`).
- `MonotonicArena` and aligned slicing helper (Phase 2).
- `FixedBlockPool` with intrusive `uint32_t` index free list and lazy high-water mark (Phase 3).
- Integration tests, ASan/UBSan hardening, and benchmarks (Phases 4–6).

---

## Build

Requires Linux x86-64, CMake >= 3.20, and a C++20 compiler.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

This builds `build/libhugepage_arena.a`, `build/test_hugepage_arena`, and generates `build/compile_commands.json`.

To run the real 2 MiB HugeTLB `/proc/self/smaps` test (skipped when `HugePages_Total=0`):

```bash
sudo sysctl vm.nr_hugepages=4
./build/test_hugepage_arena
sudo sysctl vm.nr_hugepages=0
```

---

## Documentation

- [docs/README.md](docs/README.md) — full documentation index.
- [docs/architecture.md](docs/architecture.md) — system architecture, design decisions log, risks, and primary references.
- [docs/roadmap.md](docs/roadmap.md) — checklist tracker across Phases 0–6.
- [docs/include/hugepage_arena.md](docs/include/hugepage_arena.md) — line-by-line walkthrough of `hugepage_arena.hpp`.
- [docs/src/hugepage_arena.md](docs/src/hugepage_arena.md) — line-by-line walkthrough of `hugepage_arena.cpp`.
- [docs/tests/test_hugepage_arena.md](docs/tests/test_hugepage_arena.md) — walkthrough of `tests/test_hugepage_arena.cpp`.
