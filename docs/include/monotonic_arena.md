# Walkthrough: `include/hugepage_arena/monotonic_arena.hpp`

> Interview-ready, line-by-line reference explaining [`include/hugepage_arena/monotonic_arena.hpp`](../../include/hugepage_arena/monotonic_arena.hpp), including the verified x86-64 assembly.

---

## 1. Includes & Header Hygiene (Lines 1–7)

```cpp
// Lines 1–7
#pragma once

#include <bit>
#include <cstddef>
#include <span>

#include "hugepage_arena/slice.hpp"
```

- Completely header-only so the compiler can inline `allocate()` and `reset()` directly into hot loops (constant-folding `size` and `alignment` when known at compile time).
- **Zero OS headers (`<sys/mman.h>`, `<unistd.h>`)** and zero dependency on `HugePageArena`. Works over any caller-owned `std::span<std::byte>` (HugeTLB, regular heap for ASan/UBSan tests, or `MAP_SHARED` IPC).
- Reuses `align_padding()` from `slice.hpp` so alignment math lives in one place.

---

## 2. Ownership & Move-Only Lifecycle (Lines 17–51)

```cpp
// Lines 19–25
  MonotonicArena() noexcept = default;

  explicit MonotonicArena(std::span<std::byte> region) noexcept
      : base_(region.data()),
        capacity_(region.data() != nullptr ? region.size() : 0) {}

  ~MonotonicArena() noexcept = default;
```

- **Non-owning:** Destructor is `= default` — does **not** call `munmap` or `free`. The caller (`HugePageArena` or owning buffer) manages memory lifetime.
- **`explicit`:** Prevents accidental implicit conversions from a `std::span<std::byte>` into a `MonotonicArena`.
- **Copy deleted (lines 27–28):** Two `MonotonicArena` objects holding the same `base_` with independent `offset_` cursors would silently overwrite each other's allocations.
- **Move constructor & move assignment (lines 30–51):** Transfers `(base_, capacity_, offset_)` and resets `other` to `(nullptr, 0, 0)`. Self-move guarded via `if (this == &other) return *this;`.
- **3-word footprint (24 bytes):** `base_` (8 B), `capacity_` (8 B), `offset_` (8 B). Fits cleanly in half a cache line.

---

## 3. `allocate` — Line by Line (Lines 56–76)

```cpp
// Lines 56–76
  [[nodiscard]] void* allocate(
      std::size_t size,
      std::size_t alignment = alignof(std::max_align_t)) noexcept {
    if (size == 0 || !std::has_single_bit(alignment)) {
      return nullptr;
    }

    const std::size_t avail = capacity_ - offset_;
    if (size > avail) {
      return nullptr;
    }

    const std::size_t padding = align_padding(base_ + offset_, alignment);
    if (padding > avail - size) {
      return nullptr;
    }

    std::byte* ptr = base_ + offset_ + padding;
    offset_ += padding + size;
    return ptr;
  }
```

1. **Line 59:** Returns `nullptr` without modifying `offset_` if `size == 0` (Decision #4A) or `alignment` is not a non-zero power of two (`std::has_single_bit`).
2. **Lines 63–66 (`if (size > avail)`):**
   - `avail = capacity_ - offset_` never underflows (invariant: `offset_ <= capacity_`).
   - Checking `size > avail` **before** calling `align_padding(base_ + offset_, alignment)` solves two problems at once:
     - Short-circuits empty/exhausted arenas and `SIZE_MAX` requests immediately.
     - Guarantees `avail >= size >= 1`, so `base_ != nullptr` and `base_ + offset_` is strictly valid.
3. **Lines 68–71 (`padding > avail - size`):**
   - Calls `align_padding` on the real pointer address (`base_ + offset_`), so misaligned base spans still produce properly aligned pointers.
   - Because `size <= avail` was already verified on line 64, `avail - size` cannot underflow.
   - Comparing `padding > avail - size` is mathematically identical to `padding + size > avail` with **zero overflow risk** (even when `alignment = 1ULL << 63`).
4. **Lines 73–75:** Returns `base_ + offset_ + padding` and advances `offset_` by `padding + size` (guaranteed overflow-free).

---

## 4. `reset` & Lifetime Contract (Line 79)

```cpp
// Line 79
  void reset() noexcept { offset_ = 0; }
```

- **Constant-time O(1) bulk reclamation:** All previous allocations are invalidated in one instruction.
- **Critical C++ contract:** `reset()` does **not** run destructors.
  - Safe for trivially destructible objects (`int`, POD structs, market-data events).
  - For non-trivially-destructible objects (owning FDs, heap allocations, mutexes), callers must explicitly invoke destructors (`obj->~T()`) before calling `reset()`.

---

## 5. Accessors & Private State (Lines 81–94)

- `used()` -> `offset_`
- `remaining()` -> `capacity_ - offset_`
- `capacity()` -> `capacity_`
- `data()` -> `base_` (non-`const` and `const` overloads)
- Private members: `base_ = nullptr`, `capacity_ = 0`, `offset_ = 0`.

---

## 6. Verified x86-64 Assembly (`g++ -std=c++20 -O2 -S`)

Compiled with `bench_alloc(a)` calling `a.allocate(64, 64)` and `bench_reset(a)` calling `a.reset()`:

```asm
_Z11bench_resetRN14hugepage_arena14MonotonicArenaE:
	movq	$0, 16(%rdi)
	ret
```

- `reset()` compiles to **2 instructions** (`movq` + `ret`).
- `allocate(64, 64)` compiles to pure register arithmetic (`subq`, `cmpq`, `leaq`, `andl`, `movq`, `ret`) — **zero `call` instructions, zero `syscall` instructions, zero locks, zero per-object metadata headers**.

---

## 7. Rapid-Fire Interview Questions

1. **Why delete the copy constructor on a non-owning allocator?**
   Copying duplicates the `offset_` cursor pointing at the same memory region, letting two objects hand out overlapping pointers.
2. **Why check `size > avail` before computing `align_padding(base_ + offset_, alignment)`?**
   Prevents pointer arithmetic / `reinterpret_cast` on `nullptr` for empty arenas and rejects impossible requests (`SIZE_MAX`, exhausted arena) immediately.
3. **What happens if you allocate a `std::string` via placement `new` in `MonotonicArena` and call `reset()`?**
   Its heap buffer leaks (the arena only rewinds `offset_`, it doesn't track or invoke destructors). Either restrict the arena to trivially destructible types or destroy non-trivial objects explicitly before `reset()`.
4. **Why is `MonotonicArena` not a drop-in replacement for `malloc`?**
   It cannot free individual objects out of order. It trades arbitrary lifetime flexibility for O(1) allocation, zero fragmentation, zero metadata overhead, and O(1) bulk reset.
5. **Where does `MonotonicArena` beat `std::pmr::monotonic_buffer_resource`?**
   To be measured honestly in Phase 6 — no virtual dispatch (`memory_resource` uses virtual `do_allocate`), no upstream growth fallback checks, and full control over backing HugeTLB memory.
