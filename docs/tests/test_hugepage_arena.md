# Walkthrough: `tests/test_hugepage_arena.cpp`

> Interview-ready reference explaining the **test harness**, **kernel verification helpers**, and **all 10 Phase 1 tests** in [`tests/test_hugepage_arena.cpp`](../../tests/test_hugepage_arena.cpp).

---

## 1. Test Harness (`TestStatus` + `CHECK` Macro)

```cpp
enum class TestStatus { Pass, Fail, Skip };

#define CHECK(expr)                                                           \
  do {                                                                        \
    if (!(expr)) {                                                            \
      std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #expr "\n"; \
      return TestStatus::Fail;                                                \
    }                                                                         \
  } while (false)
```

- **Why `CHECK` instead of `assert()`:** `assert()` is compiled out in Release builds (`-DNDEBUG`), turning tests into silent no-ops. `CHECK` always runs in both Debug and Release with zero external dependencies.
- **Why `do { ... } while (false)`:** Classic C/C++ macro idiom so `CHECK(x);` behaves like a single statement inside `if`/`else` blocks without dangling-`else` bugs.
- **Why `TestStatus::Skip`:** Distinguishes tests skipped due to host configuration (e.g., `HugePages_Total == 0`) from real passes — never silently report a skipped check as `[PASS]`.
- **Stringification (`#expr`):** Prints the exact failing expression along with `__FILE__` and `__LINE__`.

---

## 2. Kernel Verification Helpers

### `parse_vma_range`
Parses the leading hex address range (`start-end ...`) of a VMA header line in `/proc/self/smaps`:
- Uses `std::strtoull(..., 16)` (no exceptions).
- Verifies `dash != line.c_str() && *dash == '-'` and `after_end != dash + 1 && *after_end == ' '` so non-header lines (`Size:`, `KernelPageSize:`, `VmFlags:`) cleanly return `false`.

### `line_has_token`
Splits a line on whitespace via `std::istringstream` to match an **exact** flag token (e.g., `"ht"` in `VmFlags:`), avoiding false positives from substring matches like `"wht"`.

### `measure_touch_minor_faults`
```cpp
rusage before{};
rusage after{};
getrusage(RUSAGE_SELF, &before);

volatile std::byte* p = mem.data();
for (std::size_t offset = 0; offset < mem.size(); offset += page_size) {
  p[offset] = std::byte{1};
}

getrusage(RUSAGE_SELF, &after);
return after.ru_minflt - before.ru_minflt;
```
- `getrusage(RUSAGE_SELF, ...)` reads kernel-tracked minor page faults (`ru_minflt`) for this process.
- `volatile` prevents the compiler from eliminating the writes in optimized builds.
- Striding by `page_size` touches every single page exactly once.

---

## 3. The 10 Tests (What Each Protects)

| # | Test | What it verifies |
|---|---|---|
| 1 | `test_invalid_inputs` | Rejects `size == 0`, `page_size == 0`, non-power-of-two `3 MiB`, unaligned `2 MiB + 1`, `< 1024` (`512`), and unsupported `64 KiB` with exact `ArenaErrorCode`. |
| 2 | `test_unsupported_size_fails_even_with_fallback` | Proves `FallbackToRegularPages` does **not** mask bogus config sizes like `64 KiB` — fallback is only for runtime exhaustion (`ENOMEM`). |
| 3 | `test_strict_hugetlb_fails_when_unavailable` | With `HugePages_Total == 0`, proves `StrictHugeTLB` fails cleanly with `MappingFailed` + `sys_errno == ENOMEM` (never silent fallback). Skips cleanly if huge pages are reserved. |
| 4 | `test_explicit_fallback` | With `FallbackToRegularPages`, confirms success, `is_huge_page() == false`, `page_size() == sysconf(_SC_PAGESIZE)`, and read/write integrity across every page plus the final byte. |
| 5 | `test_base_pointer_alignment` | Confirms `reinterpret_cast<std::uintptr_t>(data()) % page_size() == 0`. |
| 6 | `test_move_construct_and_assign` | Verifies move construction transfers ownership and zeroes source (`nullptr`, `0`, `0`, `false`); verifies move assignment over a live arena replaces ownership and zeroes source without leaking. |
| 7 | `test_self_move` | Aliases via `HugePageArena& alias = arena; arena = std::move(alias);` to exercise the runtime `this == &other` guard and prove data/metadata survive intact. |
| 8 | `test_repeated_create_destroy` | Creates, writes front/back bytes, verifies, and destroys 1,000 × 2 MiB fallback arenas cleanly (checks repeated `mmap`/`munmap` stability). |
| 9 | `test_prefault_policies` | Measures `ru_minflt` on a 2 MiB / 4 KiB fallback arena (512 pages) across `None`, `TouchPages`, and `ZeroFill`; also confirms `ZeroFill` leaves untouched bytes zeroed. |
| 10 | `test_real_hugetlb_smaps` | Skips cleanly on `ENOMEM`. When huge pages are reserved, parses `/proc/self/smaps` strictly within the VMA enclosing `arena.data()` and checks `KernelPageSize: 2048 kB` and `VmFlags` token `ht`. |

---

## 4. Real Measured Results (Both Host States Verified)

### With `HugePages_Total = 0` (4 KiB Fallback)
```text
minor faults (2 MiB / 4 KiB): none=512 touch=0 zero=0
Summary: 9 passed, 1 skipped, 0 failed   # real_hugetlb_smaps skipped
```

### With `vm.nr_hugepages = 4` (Real 2 MiB HugeTLB)
```text
minor faults (2 MiB / 2048 KiB): none=1 touch=0 zero=0
[PASS] real_hugetlb_smaps
Summary: 9 passed, 1 skipped, 0 failed   # strict_hugetlb_fails_when_unavailable skipped
```

- **Key proof:** Touching all 512 × 4 KiB offsets lazily caused **512 minor page faults** on ordinary 4 KiB pages vs. **1 minor page fault** on a 2 MiB HugeTLB page — and **0 faults** after `TouchPages` or `ZeroFill` prefaulting.
- **`real_hugetlb_smaps` passed** against the real kernel `/proc/self/smaps` VMA entry (`KernelPageSize: 2048 kB` and `VmFlags: ht`).
- **Why `test_explicit_fallback` and `test_prefault_policies` were updated after the first HugeTLB run:** When huge pages *are* available, `FallbackToRegularPages` succeeds with HugeTLB first (as designed!), so those tests check the actual returned `is_huge_page()` and `page_size()` rather than hardcoding 4 KiB.
- **Why `test_repeated_create_destroy` took ~0.72 s on 4 KiB:** 1,000 iterations × 2 MiB prefaulted = ~2 GiB of anonymous 4 KiB page faults and kernel zeroing.

To re-run with real 2 MiB HugeTLB pages:
```bash
sudo sysctl vm.nr_hugepages=4
./build/test_hugepage_arena
sudo sysctl vm.nr_hugepages=0
```

---

## 5. Subtle Lesson Caught During Review

- Originally `main()` printed `std::size(kTests) - failures - skipped` where `failures` and `skipped` were `int` and `std::size(kTests)` was `std::size_t`.
- That caused an **implicit signed-to-unsigned conversion** (and GCC's `-Wconversion` does **not** include `-Wsign-conversion` for C++!).
- Fixed by tracking `std::size_t passed`, `skipped`, and `failures` directly — zero mixed signed/unsigned arithmetic, zero subtraction wrap-around risk.

---

## 6. Rapid-Fire Interview Questions

1. **Why not just trust `arena.is_huge_page()` in tests?**
   Testing a class solely via its own boolean is circular. Parsing `/proc/self/smaps` (`KernelPageSize` + `VmFlags: ht`) verifies the kernel's actual page-table backing.
2. **Why parse the exact VMA header range in `/proc/self/smaps` instead of grepping for `"2048 kB"`?**
   A process can contain multiple mappings (including THP). Matching `start <= addr < end` ensures you inspect *your* arena's VMA and no other.
3. **Why use `CHECK` instead of `assert()`?**
   `assert()` disappears under `-DNDEBUG` in Release builds, leaving zero test coverage when testing optimized code.
4. **Why verify `ru_minflt` with `PrefaultPolicy::None` vs `TouchPages`?**
   Demonstrates concretely that `mmap` reserves virtual memory lazily while prefaulting moves minor page faults out of the hot path into startup.
5. **Why doesn't `-Wconversion` catch `std::size_t - int`?**
   In GCC for C++, signed/unsigned conversion warnings require `-Wsign-conversion` explicitly.
