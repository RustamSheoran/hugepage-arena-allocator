# Walkthrough: `include/hugepage_arena/fixed_block_pool.hpp`

> Interview-ready, line-by-line reference explaining [`include/hugepage_arena/fixed_block_pool.hpp`](../../include/hugepage_arena/fixed_block_pool.hpp).

---

## 1. Core Design (Decisions #5A, #6B, #7B)

- **Intrusive `uint32_t` index free list (#6B):** Empty slots store the index of the next free slot inside their own first 4 bytes (`InvalidIndex = UINT32_MAX`). Half the minimum block size of `void*` (4 B vs 8 B), position-independent / relocatable, trivial bounds check, and matches `itch-xsk`'s 32-bit `OrderNode` slab indices directly.
- **Lazy high-water mark (#7B):** O(1) construction (no loop threading millions of slots). Fresh indices `0..capacity-1` are bumped sequentially until needed; freed indices are recycled **LIFO** (cache-hot!) from `free_head_`. Safe because `HugePageArena` prefaults upfront (#3C).
- **Debug checks, zero-overhead Release (#5A):** `#ifndef NDEBUG` validates bounds, alignment, foreign pointers, and double-frees; Release builds compile all checks out completely.
- **Non-owning & decoupled:** Operates on any `std::span<std::byte>` with zero OS headers.

---

## 2. Constructor & Stride Math (Lines 32–67)

```cpp
// Lines 39–48
const std::size_t effective_align = std::max(block_alignment, alignof(std::uint32_t));
const std::size_t min_size = std::max(block_size, sizeof(std::uint32_t));

const std::size_t remainder = min_size & (effective_align - 1);
const std::size_t stride_pad = (remainder == 0) ? 0 : (effective_align - remainder);
if (stride_pad > std::numeric_limits<std::size_t>::max() - min_size) {
  return;
}
const std::size_t stride = min_size + stride_pad;
```

- Rejects empty/null spans, `block_size == 0`, or non-power-of-two `block_alignment` cleanly (leaves an empty pool with `capacity() == 0`, no exceptions).
- Forces `effective_align >= alignof(uint32_t)` and `min_size >= sizeof(uint32_t)` so every empty block fits the intrusive link.
- Rounds `stride` up to a multiple of `effective_align` with overflow checking, guaranteeing every slot address (`base_ + idx * stride_`) satisfies `effective_align`.
- Calls `align_padding(region.data(), effective_align)` from `slice.hpp` so misaligned input spans still align every slot.
- Caps `capacity_` at `InvalidIndex` (`UINT32_MAX`), reserving `UINT32_MAX` strictly as the sentinel value (valid indices are `0 .. UINT32_MAX - 1`).

---

## 3. Move-Only Lifecycle & Footprint (Lines 69–102, 249–271)

- Copy is `= delete` (two pools sharing the same `base_` and independent free lists would corrupt memory immediately).
- Move constructor & move assignment transfer all 8 fields and call `clear_state()` on the moved-from pool (self-move guarded via `if (this == &other)`).
- Total object size: 48 bytes (fits inside one 64-byte cache line!).

---

## 4. Index API — `allocate_index`, `deallocate_index`, `at` (Lines 106–143)

```cpp
// Lines 106–121
  [[nodiscard]] std::uint32_t allocate_index() noexcept {
    if (free_head_ != InvalidIndex) {
      const std::uint32_t idx = free_head_;
      free_head_ = read_next(idx);
      ++used_;
      return idx;
    }

    if (next_unused_ < capacity_) {
      const std::uint32_t idx = next_unused_++;
      ++used_;
      return idx;
    }

    return InvalidIndex;
  }
```

- Checks recycled LIFO stack first (`free_head_ != InvalidIndex`), then bumps `next_unused_`, else returns `InvalidIndex`.
- `deallocate_index(idx)`: in Debug verifies `idx < next_unused_` and `!is_in_free_list(idx)`; in Release is literally 3 instructions (`write_next`, `free_head_ = idx`, `--used_`).
- `at(idx)`: widens `idx` to `std::size_t` **before** multiplying by `stride_` (`static_cast<std::size_t>(idx) * stride_`) to prevent 32-bit overflow on pools > 4 GiB.

---

## 5. Pointer API — `allocate` & `deallocate` (Lines 146–170)

- `allocate()` calls `allocate_index()` and returns `nullptr` on `InvalidIndex`, otherwise `at(idx)`.
- `deallocate(void* ptr)`:
  - Safe no-op on `nullptr`.
  - Computes offset using **`std::uintptr_t` subtraction** (`addr - base_addr`) instead of raw pointer subtraction — subtracting unrelated pointers is UB in C++ even in Debug builds!
  - Debug asserts verify `base_ != nullptr`, `addr >= base_addr`, `offset % stride_ == 0`, and `offset / stride_ < next_unused_`.

---

## 6. `reset()` (Lines 173–177)

- O(1): sets `next_unused_ = 0`, `free_head_ = InvalidIndex`, `used_ = 0`.
- Does **not** invoke destructors (callers must destroy non-trivial objects explicitly before calling `reset()`).

---

## 7. Typed Object Helpers — `create<T>` & `destroy` (Lines 181–212)

- `create<T>(Args&&...)`:
  - Returns `nullptr` (without allocating) if `sizeof(T) > block_size_` or `alignof(T) > block_alignment_` in both Debug and Release builds.
  - Uses C++20 `std::construct_at` for placement construction.
  - Propagates `noexcept(std::is_nothrow_constructible_v<T, Args...>)`.
  - Guarded with `#if defined(__cpp_exceptions)`: if `T`'s constructor throws, returns `idx` to the pool before rethrowing (no leaked slot) while staying 100% compatible with `-fno-exceptions`.
- `destroy(T* obj)`: safe no-op on `nullptr`, calls `std::destroy_at(obj)` (`~T()`), then `deallocate(obj)`.

---

## 8. Strict-Aliasing-Safe Free-List Links (Lines 225–247)

```cpp
// Lines 227–235
  [[nodiscard]] std::uint32_t read_next(std::uint32_t idx) const noexcept {
    std::uint32_t next = InvalidIndex;
    std::memcpy(&next, base_ + static_cast<std::size_t>(idx) * stride_, sizeof(next));
    return next;
  }

  void write_next(std::uint32_t idx, std::uint32_t next) noexcept {
    std::memcpy(base_ + static_cast<std::size_t>(idx) * stride_, &next, sizeof(next));
  }
```

- Avoids strict-aliasing / object-lifetime UB from dereferencing `*reinterpret_cast<std::uint32_t*>(slot)` on raw `std::byte` storage.
- Compiles to a single 32-bit `mov` load/store under `-O2`.
- `is_in_free_list` (lines 238–247) is compiled **only** under `#ifndef NDEBUG` and caps traversal at `steps <= capacity_` so even a corrupted cycle cannot hang forever.

---

## 9. Rapid-Fire Interview Questions

1. **Why not just return `void*` like `malloc`?**
   `itch-xsk` links 64-byte `OrderNode`s using 32-bit indices (half the pointer footprint). Exposing `allocate_index()` / `deallocate_index()` / `at()` avoids awkward pointer-to-index conversion on every hot-path operation.
2. **Why `std::memcpy` instead of `*reinterpret_cast<uint32_t*>(...)`?**
   Avoids strict-aliasing and C++ object-lifetime UB on raw byte storage, and GCC/Clang optimize a 4-byte `memcpy` into a single `movl` instruction.
3. **Why does `deallocate_index` have no double-free check in Release?**
   An intrusive free list stores zero metadata per allocated block. O(1) double-free detection would require a side bitmap (extra memory + an extra cache miss per alloc/free). Checking in Debug catches bugs during testing with zero production overhead.
4. **Why widen `idx` to `std::size_t` before multiplying by `stride_`?**
   `uint32_t * size_t` promotes automatically, and writing the explicit cast documents the intent and prevents accidental 32-bit overflow if `stride_` were ever changed to `uint32_t`.
5. **What happens if `T`'s constructor throws inside `create<T>`?**
   Under normal builds (with exceptions enabled), the `catch (...)` block returns the slot index back to the pool and rethrows so the slot is never leaked. Under `-fno-exceptions`, the `try/catch` compiles away cleanly.
