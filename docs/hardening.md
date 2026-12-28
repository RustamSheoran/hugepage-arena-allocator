# Correctness, Hardening & Diagnostics (Phase 5)

This document records the build configurations, compiler warning policy, sanitizer results, `MAP_HUGETLB` tooling limitations, and `gdb` / `objdump` commands for `hugepage-arena-allocator`.

---

## 1. Compiler Flags & Why Not `-Ofast`

- **Warnings (all targets — library and every test):**
  `-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow`
  - Note: GCC's `-Wconversion` does **not** include `-Wsign-conversion` for C++, so `-Wsign-conversion` is enabled explicitly.
- **Optimization (`Release`):** CMake `Release` uses **`-O3 -DNDEBUG`**.
- **Why `-Ofast` is intentionally avoided:**
  - `-Ofast` enables `-ffast-math` (breaks IEEE 754 floating-point semantics).
  - This library performs pure integer/pointer arithmetic, so `-Ofast` provides zero benefit over `-O3` while risking silent math bugs if flags ever leak into downstream pricing/risk projects.

---

## 2. Build Configurations

```bash
# Debug (assertions + O(N) double-free checks enabled)
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build && ctest --test-dir build --output-on-failure

# Release (-O3 -DNDEBUG; zero-overhead hot path)
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release
cmake --build build-release && ctest --test-dir build-release --output-on-failure

# ASan + UBSan (AddressSanitizer + UndefinedBehaviorSanitizer)
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DHUGEPAGE_ARENA_ENABLE_SANITIZERS=ON
cmake --build build-asan && ctest --test-dir build-asan --output-on-failure
```

*(All `build/` and `build-*/` directories are ignored by `.gitignore`.)*

---

## 3. Debug vs. Release Verification Results

Measured with `vm.nr_hugepages = 4` (real 2 MiB HugeTLB backing):

| Target | Debug | Release (`-O3 -DNDEBUG`) | Why it changed |
|---|---:|---:|---|
| `test_hugepage_arena` | `0.16 s` | `0.16 s` | Dominated by 1,000x kernel `mmap`/`munmap` + prefault loop |
| `test_monotonic_arena` | `0.00 s` | `0.00 s` | Pure register arithmetic |
| `test_fixed_block_pool` | `0.28 s` | `0.00 s` | 4 `fork()` death tests compile out under `-DNDEBUG` |
| `test_integration` | `1.26 s` | `0.00 s` | Debug-only O(N) `is_in_free_list()` double-free check (~134M steps on 16,384 frees) compiles out under `-DNDEBUG` |

---

## 4. Sanitizer & Tooling Limitations on `MAP_HUGETLB`

### Real Discovery: ASan Shadow Memory Causes Extra Minor Faults
Under `build-asan` on a 2 MiB HugeTLB page, `test_prefault_policies` measured:

```text
minor faults (2 MiB / 2048 KiB): none=65 touch=63 zero=0
```

Why? **Exact math:**
- ASan maintains **1 byte of shadow memory per 8 bytes of application memory** (`2 MiB / 8 = 256 KiB = 64 × 4 KiB` shadow pages).
- `PrefaultPolicy::None`: `1` HugeTLB fault + `64` ASan shadow-page faults = **`65`**.
- `PrefaultPolicy::TouchPages`: writes 1 byte per 2 MiB, faulting the 1 HugeTLB page + **1** shadow page during `create()`, leaving **`63`** shadow pages unfaulted until the test loop checks every 4 KiB offset!
- `PrefaultPolicy::ZeroFill`: ASan's intercepted `memset` checks all 64 shadow pages during `create()`, leaving **`0`**.

Because of this, `test_prefault_policies` relaxes the `TouchPages` minor-fault bound under AddressSanitizer (or skips the strict fault-count assertion when `__SANITIZE_ADDRESS__` is defined) — real kernel minor-fault verification always runs in **non-sanitized** Debug and Release builds.

### Intra-Arena Out-of-Bounds Visibility
- **AddressSanitizer (ASan):** Automatically instruments stack variables, globals, and `malloc`/`free`. It does **not** automatically place redzones around individual objects inside a raw `mmap` / `MAP_HUGETLB` slab.
  - Mitigation: unit tests for `MonotonicArena` and `FixedBlockPool` run over ordinary stack buffers (`std::array<std::byte, ...>`) so buffer-end overruns remain visible. Deeper intra-slab catching requires explicit `__asan_poison_memory_region` / `__asan_unpoison_memory_region` annotations on free/unallocated bytes.
- **Valgrind:** Has limited/inconsistent support for explicit `MAP_HUGETLB` mappings depending on kernel and Valgrind version; run Valgrind against 4 KiB fallback builds when needed.
- **Never benchmark sanitized builds:** ASan/UBSan add heavy instrumentation and shadow-memory traffic. Benchmarks always run in `Release` (`-O3 -DNDEBUG`).

---

## 5. `gdb` & Assembly Inspection (`objdump`)

Both `gdb` (18.1) and `objdump` (2.47) are already installed — zero extra setup required.

### Quick `gdb` Session
```bash
gdb ./build/test_integration
# Inside gdb:
(gdb) break test_shared_sliced_arena
(gdb) run
(gdb) next
(gdb) print backing.page_size_
(gdb) print backing.is_huge_page_
(gdb) x/16bx backing.data_       # inspect raw bytes in hex
(gdb) bt                         # backtrace on crash/assert
(gdb) quit
```

### Quick Assembly Dump (Intel Syntax, Demangled C++ Names)
Inspect the compiled `Release` binary (`-O3`):
```bash
objdump -d -C -M intel ./build-release/libhugepage_arena.a
```

Inspect any header-only hot-path method directly via `g++ -S`:
```bash
g++ -std=c++20 -O3 -DNDEBUG -Iinclude -masm=intel -S -o - -x c++ - <<'EOF' | grep -vE '^\s*\.'
#include "hugepage_arena/monotonic_arena.hpp"
void* bench_alloc(hugepage_arena::MonotonicArena& a) { return a.allocate(64, 64); }
void bench_reset(hugepage_arena::MonotonicArena& a) { a.reset(); }
EOF
```

*Tip:* Add `-fverbose-asm` to `g++ -S` to interleave C++ source lines as comments next to the generated x86-64 instructions.
