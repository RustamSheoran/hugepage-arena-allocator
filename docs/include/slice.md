# Walkthrough: `include/hugepage_arena/slice.hpp`

> Interview-ready, line-by-line reference explaining [`include/hugepage_arena/slice.hpp`](../../include/hugepage_arena/slice.hpp).

---

## 1. Includes & Constants (Lines 1–11)

```cpp
// Lines 1–11
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>

namespace hugepage_arena {

inline constexpr std::size_t CacheLineSize = 64;
inline constexpr std::size_t CachePairSize = 128;
```

- **`<bit>`:** C++20 `std::has_single_bit()` for exact power-of-two checks.
- **`<cstdint>`:** `std::uintptr_t` (unsigned integer guaranteed large enough to hold a pointer address on x86-64).
- **`<span>`:** `std::span<std::byte>` (non-owning pointer + length).
- **Zero OS headers:** works identically over `HugePageArena`, heap test buffers, or `MAP_SHARED` IPC mappings.
- **`CacheLineSize = 64`:** x86-64 L1/L2/L3 cache-line size. Default slice alignment so adjacent regions don't accidentally share a cache line.
- **`CachePairSize = 128`:** Two cache lines. Useful in multi-core IPC code (e.g., `shmbus-mc`) to defeat x86-64 spatial / adjacent-cache-line prefetchers.

---

## 2. `align_padding` (Lines 15–21)

```cpp
// Lines 15–21
[[nodiscard]] inline std::size_t align_padding(const void* ptr,
                                               std::size_t alignment) noexcept {
  const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
  const std::size_t remainder =
      static_cast<std::size_t>(addr & (alignment - 1));
  return (remainder == 0) ? 0 : (alignment - remainder);
}
```

- **Why a shared helper:** Both `slice_aligned` and `MonotonicArena::allocate` need the exact same math. Keeping it here avoids duplicating subtle bit arithmetic.
- **Why align the *pointer address* (`ptr`) instead of an offset:** Aligning an offset from a misaligned base produces a misaligned pointer! For example, if `ptr == 0x1003` and `alignment == 64`, `remainder = 3` and `padding = 61`, advancing to `0x1040` (truly 64-byte aligned).
- **Why `addr & (alignment - 1)` works:** When `alignment` is a power of two (`2^k`), `alignment - 1` is a bitmask of the lowest `k` bits, so bitwise AND equals `addr % alignment` with zero division instruction.
- **Why `(remainder == 0) ? 0 : (alignment - remainder)`:**
  - If already aligned (`remainder == 0`), adds `0` bytes (never wastes a full `alignment` bytes!).
  - Otherwise computes the exact forward distance without adding `addr + alignment - 1` (which can overflow near `UINTPTR_MAX`).
- **Precondition:** Caller **must** check `std::has_single_bit(alignment)` first (`alignment == 0` would underflow `alignment - 1` to `SIZE_MAX`; non-power-of-two breaks the bitmask equivalence to modulo).
- **`inline`:** Required when defining a non-template function inside a header included by multiple `.cpp` files (prevents multiple-definition linker errors).

---

## 3. `slice_aligned` (Lines 27–42)

```cpp
// Lines 27–42
[[nodiscard]] inline std::span<std::byte> slice_aligned(
    std::span<std::byte>& remaining, std::size_t size,
    std::size_t alignment = CacheLineSize) noexcept {
  if (size == 0 || !std::has_single_bit(alignment) || remaining.empty()) {
    return {};
  }

  const std::size_t padding = align_padding(remaining.data(), alignment);
  if (padding > remaining.size() || size > remaining.size() - padding) {
    return {};
  }

  std::span<std::byte> result = remaining.subspan(padding, size);
  remaining = remaining.subspan(padding + size);
  return result;
}
```

- **Line 30:** Rejects `size == 0` (consistent with Decision #4A), invalid alignment, and empty input before touching `remaining.data()`.
- **Lines 34–37 (overflow-safe bounds check):**
  - First verifies `padding <= remaining.size()` so `remaining.size() - padding` **cannot underflow**.
  - Then verifies `size <= remaining.size() - padding` instead of `padding + size <= remaining.size()` (which wraps around when `size` is near `SIZE_MAX`!).
  - Returns `{}` and leaves `remaining` **completely unchanged** on failure (strong exception/state guarantee).
- **Lines 39–41:**
  - `remaining.subspan(padding, size)` returns the aligned sub-region of length `size`.
  - `remaining.subspan(padding + size)` advances `remaining` past the carved region (addition is guaranteed overflow-free because lines 35 proved `padding + size <= remaining.size()`).
  - *Note:* Any alignment padding bytes skipped at the front stay unused between the previous end and the new slice start.

---

## 4. How It Is Used

```cpp
std::span<std::byte> free_space = arena.bytes();  // e.g., 4 MiB HugePageArena

auto scratch_mem = hugepage_arena::slice_aligned(free_space, 2ULL * 1024 * 1024);
auto pool_mem    = hugepage_arena::slice_aligned(free_space, 2ULL * 1024 * 1024,
                                                 hugepage_arena::CachePairSize);
```

- `HugePageArena` stays pure (no allocation/slicing methods inside it).
- `scratch_mem` and `pool_mem` are guaranteed disjoint and properly aligned.

---

## 5. Rapid-Fire Interview Questions

1. **Why check `padding > remaining.size() || size > remaining.size() - padding` instead of `padding + size > remaining.size()`?**
   Addition can overflow `std::size_t` when `size` is near `SIZE_MAX`, silently bypassing the bounds check and slicing outside the buffer. Subtraction checks cannot overflow.
2. **Why does `align_padding` take `const void*` instead of an integer offset?**
   An aligned offset only gives an aligned pointer if the base address is already aligned. Computing padding on the real `uintptr_t` address works even on arbitrary misaligned spans.
3. **Why offer both `64` B and `128` B alignment constants?**
   `64` B matches a single x86-64 cache line. `128` B isolates structures from Intel/AMD adjacent-cache-line prefetchers when multiple cores touch neighboring regions (relevant in `shmbus-mc`).
4. **Why leave `remaining` unmodified when `slice_aligned` fails?**
   So failed requests never corrupt the cursor or permanently lose space in the parent buffer.
