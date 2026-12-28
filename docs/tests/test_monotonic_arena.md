# Walkthrough: `tests/test_monotonic_arena.cpp`

> Interview-ready reference explaining the 7 tests and compiler checks in [`tests/test_monotonic_arena.cpp`](../../tests/test_monotonic_arena.cpp).

---

## 1. Test Harness & Strict Flags

- Uses the same zero-dependency `CHECK` macro as `test_hugepage_arena.cpp` (works in both Debug and Release builds, unlike `assert()`).
- Tracks `std::size_t passed` and `std::size_t failures` (no signed/unsigned mixing).
- Compiled in `CMakeLists.txt` with **`-Wsign-conversion`** enabled in addition to `-Wall -Wextra -Wpedantic -Wconversion -Wshadow`.
- All tests run on stack-allocated `std::array<std::byte, ...>` buffers — proving `MonotonicArena` and `slice_aligned` are completely decoupled from `HugePageArena` and `mmap`, and ready for full ASan/UBSan coverage in Phase 5.

---

## 2. The 7 Tests (What Each Protects)

| # | Test | What it verifies |
|---|---|---|
| 1 | `test_zero_size_and_empty_arena` | Default-empty arena and empty `std::span<std::byte>{}` have `capacity() == 0` and return `nullptr` on any allocation; live arena returns `nullptr` on `allocate(0, 8)` without advancing `used()` (Decision #4A). |
| 2 | `test_invalid_alignments` | Rejects `0`, `3`, `5`, `6`, `12`, `48`, `100` (non-zero non-powers-of-two and `0`) and leaves `used()` unchanged after a prior valid allocation. |
| 3 | `test_alignments_and_non_overlap` | Allocates across `1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 4096` bytes; checks address alignment (`addr % align == 0`), monotonic non-overlap (`addr >= prev_end`), and tag integrity across every allocated byte. |
| 4 | `test_misaligned_base` | Wraps `buf.data() + 3` in a `std::span`; verifies `allocate(16, 64)` returns a true 64-byte-aligned pointer (61 bytes padding + 16 bytes = 77 bytes used), and `allocate(32, 128)` returns a true 128-byte-aligned pointer. |
| 5 | `test_overflow_and_exact_fit_exhaustion` | Rejects `SIZE_MAX`, `SIZE_MAX - 7`, extreme alignment `1ULL << 63`, `remaining + 1`, and cases where `size` fits alone but `padding + size` overflows capacity; verifies exact-fit leaves `remaining() == 0` and the next byte fails cleanly. |
| 6 | `test_bulk_reset_and_reuse` | Exhausts the arena, calls `reset()`, verifies `used() == 0` and `remaining() == capacity()`, confirms re-allocation returns the exact starting pointer, and verifies move construction zeroes out the source arena. |
| 7 | `test_slice_aligned` | Tests `slice_aligned` from a misaligned base (`buf.data() + 5`) at both `CacheLineSize` (64 B) and `CachePairSize` (128 B); verifies disjointness, confirms failed slices (`0`, bad align `48`, too big, `SIZE_MAX`) leave `remaining` completely unchanged, and runs two independent `MonotonicArena`s over the carved slices. |

---

## 3. Verified Result

```text
[PASS] zero_size_and_empty_arena
[PASS] invalid_alignments
[PASS] alignments_and_non_overlap
[PASS] misaligned_base
[PASS] overflow_and_exact_fit_exhaustion
[PASS] bulk_reset_and_reuse
[PASS] slice_aligned

Summary: 7 passed, 0 failed
```

Also verified via `g++ -std=c++20 -O2 -S`: zero `call` or `syscall` instructions in `MonotonicArena::allocate(64, 64)` and `MonotonicArena::reset()`.

---

## 4. Subtle C++ Note Caught While Writing Test 1

- Initially wrote `std::span<std::byte>{nullptr, 128}`, which fails to compile (`std::nullptr_t` is not a `contiguous_iterator`) and constructing a non-empty `std::span` from a null pointer violates `std::span`'s C++20 precondition.
- Switched to `std::span<std::byte>{}` so the test stays completely valid and UB-free.
