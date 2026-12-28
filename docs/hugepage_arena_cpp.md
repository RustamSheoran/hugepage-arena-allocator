# Walkthrough: `src/hugepage_arena.cpp` (Current State — Part 1 & Part 2a)

> Interview-ready, line-by-line reference explaining **what** each line currently in [`src/hugepage_arena.cpp`](../src/hugepage_arena.cpp) does, **why** it exists, **what breaks without it**, and **how to explain it in an interview**.  
> *Note:* Part 2b (`mmap`, `MAP_HUGE_SHIFT`, explicit fallback, and prefaulting) is not written into `create()` yet and will be added to this doc once implemented.

---

## 1. Includes

```cpp
// Lines 1–7
#include "hugepage_arena/hugepage_arena.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <bit>
#include <cstdio>
```

- **`"hugepage_arena/hugepage_arena.hpp"`** — Placed **first** on purpose (Google C++ convention). Guarantees the header compiles cleanly on its own without accidentally relying on something included above it.
- **`<sys/mman.h>`** — Linux/POSIX memory mapping header giving us `munmap()` (and `mmap()` / `MAP_HUGETLB` in Part 2b). Kept strictly inside `.cpp`, never leaked into the public header.
- **`<unistd.h>`** — POSIX header giving us `access()` and `F_OK` (and `sysconf()` in Part 2b).
- **`<bit>`** — C++20 header giving us `std::has_single_bit()` (exact power-of-two check without hand-rolled bit-tricks).
- **`<cstdio>`** — Gives us `std::snprintf()` so we can format the sysfs path into a stack buffer with **zero heap allocation**.

---

## 2. Namespaces & Internal Helpers

```cpp
// Lines 9–11
namespace hugepage_arena {

namespace {
```

- **`namespace hugepage_arena`** — Matches the declarations in `hugepage_arena.hpp`.
- **Anonymous `namespace { ... }` (lines 11–44):** Gives every helper inside it **internal linkage** (private to `src/hugepage_arena.cpp`).
  - **What breaks without it:** The helper symbols get exported into `libhugepage_arena.a` and can cause linker symbol collisions if a downstream project (`itch-xsk`, `shmbus-mc`, `ouch-risk-sim`) defines its own `validate_options`.

---

## 3. `is_supported_huge_page_size`

```cpp
// Lines 13–26
bool is_supported_huge_page_size(std::size_t page_size) noexcept {
  if (page_size < 1024 || page_size % 1024 != 0) {
    return false;
  }

  char path[64]{};
  const int written = std::snprintf(path, sizeof(path),
                                    "/sys/kernel/mm/hugepages/hugepages-%zukB",
                                    page_size / 1024);
  if (written <= 0 || static_cast<std::size_t>(written) >= sizeof(path)) {
    return false;
  }
  return access(path, F_OK) == 0;
}
```

- **Lines 14–16 (`page_size < 1024 || page_size % 1024 != 0`):**
  Linux sysfs names huge page directories in **KiB** (`hugepages-2048kB`, `hugepages-1048576kB`). Checking divisibility by `1024` prevents integer division truncation (e.g., `1500 / 1024 == 1`).
- **Line 18 (`char path[64]{};`):**
  Zero-initialized 64-byte stack buffer — **zero `malloc`**, cannot throw `std::bad_alloc` inside a `noexcept` function (unlike `std::string` + `std::to_string`).
- **Lines 19–21 (`std::snprintf`):**
  Formats `/sys/kernel/mm/hugepages/hugepages-<KB>kB` safely bounded by `sizeof(path)`. `%zu` is the exact format specifier for `std::size_t`.
- **Lines 22–24 (`written <= 0 || static_cast<std::size_t>(written) >= sizeof(path)`):**
  `std::snprintf` returns the number of characters that *would* have been written (excluding the null terminator `'\0'`). Checking `>= sizeof(path)` guarantees the path was **not truncated** before calling `access()`.
  - `static_cast<std::size_t>(written)` is safe *only* because `written <= 0` was already handled on the left side of `||` (short-circuit evaluation!).
- **Line 25 (`access(path, F_OK) == 0`):**
  Checks whether that sysfs directory exists on this kernel (`F_OK` = existence test). Avoids pulling in heavy `<filesystem>`.
- **Interview point:** *"Huge page sizes are kernel/architecture dependent — on x86-64 Linux, `/sys/kernel/mm/hugepages` tells you which sizes actually exist (2 MiB and 1 GiB on this host). Never assume 2 MiB is universal."*

---

## 4. `validate_options`

```cpp
// Lines 28–42
ArenaError validate_options(const CreateOptions& options) noexcept {
  if (options.size_bytes == 0) {
    return {ArenaErrorCode::InvalidSize, 0};
  }
  if (!std::has_single_bit(options.huge_page_size)) {
    return {ArenaErrorCode::InvalidPageSize, 0};
  }
  if (options.size_bytes % options.huge_page_size != 0) {
    return {ArenaErrorCode::InvalidSize, 0};
  }
  if (!is_supported_huge_page_size(options.huge_page_size)) {
    return {ArenaErrorCode::UnsupportedHugePageSize, 0};
  }
  return {};
}
```

Checks run from cheapest/most fundamental to kernel-facing (fail fast!):

- **Lines 29–31 (`size_bytes == 0`):** `mmap` with length `0` fails with `EINVAL` anyway; catch it cleanly as `InvalidSize`.
- **Lines 32–34 (`!std::has_single_bit(options.huge_page_size)`):**
  Every valid hardware page size is a non-zero power of two (`2^k`). `std::has_single_bit(0)` returns `false`, so this catches both `0` and bogus values like `3 MiB` — and guarantees `size_bytes % huge_page_size` below can never divide by zero!
- **Lines 35–37 (`size_bytes % huge_page_size != 0`):**
  Enforces Decision #2A (reject unaligned sizes instead of silently rounding up and consuming an extra 2 MiB / 1 GiB huge page). Also satisfies `mmap`/`munmap` length alignment rules for HugeTLB.
- **Lines 38–40 (`!is_supported_huge_page_size(...)`):**
  Rejects power-of-two sizes that aren't supported by this kernel (e.g., `64 KiB` or `512 KiB` on x86-64). Runs even when `FallbackToRegularPages` is set, because fallback is for *exhausted* huge pages (`ENOMEM`), not broken configs.
- **Line 41 (`return {};`):**
  Returns `{ArenaErrorCode::Ok, 0}` — all checks passed.

---

## 5. Private Constructor

```cpp
// Lines 46–52
HugePageArena::HugePageArena(std::byte* data, std::size_t size,
                             std::size_t page_size, bool is_huge_page) noexcept
    : data_(data),
      size_(size),
      page_size_(page_size),
      is_huge_page_(is_huge_page) {
}
```

- Uses a **member initializer list** in the exact same order fields are declared in `hugepage_arena.hpp` (avoids `-Wreorder` warnings and default-init-then-assign).
- Marked `private` in the header so only `HugePageArena::create()` can stamp a mapped handle.

---

## 6. Destructor

```cpp
// Lines 54–58
HugePageArena::~HugePageArena() noexcept {
  if (data_ != nullptr) {
    munmap(data_, size_);
  }
}
```

- **Why `if (data_ != nullptr)`?** Empty or moved-from arenas have `data_ == nullptr` and `size_ == 0`; calling `munmap(nullptr, 0)` is invalid (`EINVAL`).
- Passes the **exact** `data_` and `size_` originally used with `mmap` — required on Linux HugeTLB mappings (unaligned `munmap` fails with `EINVAL` and leaks huge pages until process exit).
- `std::byte*` converts implicitly to `void*` (what `munmap` expects).
- Marked `noexcept` (throwing from destructors terminates the program).

---

## 7. Move Constructor

```cpp
// Lines 60–69
HugePageArena::HugePageArena(HugePageArena&& other) noexcept
    : data_(other.data_),
      size_(other.size_),
      page_size_(other.page_size_),
      is_huge_page_(other.is_huge_page_) {
  other.data_ = nullptr;
  other.size_ = 0;
  other.page_size_ = 0;
  other.is_huge_page_ = false;
}
```

- Transfers ownership from `other` into a **brand-new** `HugePageArena`.
- **Lines 65–68 (critical!):** Resets `other` back to empty (`nullptr`, `0`, `0`, `false`).
  - **What breaks without it:** Both `this` and `other` hold the same pointer, so `munmap` gets called **twice** on the same address range when both leave scope (double-unmap bug!).

---

## 8. Move Assignment Operator

```cpp
// Lines 71–91
HugePageArena& HugePageArena::operator=(HugePageArena&& other) noexcept {
  if (this == &other) {
    return *this;
  }

  if (data_ != nullptr) {
    munmap(data_, size_);
  }

  data_ = other.data_;
  size_ = other.size_;
  page_size_ = other.page_size_;
  is_huge_page_ = other.is_huge_page_;

  other.data_ = nullptr;
  other.size_ = 0;
  other.page_size_ = 0;
  other.is_huge_page_ = false;

  return *this;
}
```

- **Lines 72–74 (`if (this == &other)`):** Self-move guard (`arena = std::move(arena);`). Without it, lines 76–78 would `munmap` the arena's own memory and lines 85–88 would wipe its pointer to `nullptr`!
- **Lines 76–78 (`munmap` old mapping *first*):** Unlike the move constructor, `this` **already exists** and might already own a mapping. Releasing it before overwriting `data_` prevents leaking kernel huge pages until process exit.
- **Lines 80–88:** Steals `other`'s 4 fields, then resets `other` to empty.
- **Line 90 (`return *this;`):** Standard C++ assignment convention (allows chained assignments like `a = b = std::move(c)`).

---

## 9. `HugePageArena::create` (Current Validation-Only Stub)

```cpp
// Lines 93–101
CreateResult HugePageArena::create(const CreateOptions& options) noexcept {
  const ArenaError err = validate_options(options);
  if (err.code != ArenaErrorCode::Ok) {
    return {{}, err};
  }

  // Part 2b: mmap + fallback + prefault goes right here.
  return {};
}
```

- Calls `validate_options(options)` first. If invalid, returns an empty `HugePageArena` (`{}`) plus the exact `ArenaError`.
- **Current limitation:** If validation *passes*, it temporarily returns `{}` (empty arena with `Ok`). Part 2b replaces line 99–100 with `huge_page_flag()`, `mmap()`, explicit fallback handling, and `prefault_region()`.

---

## 10. Rapid-Fire Interview Questions

1. **Why is `is_supported_huge_page_size` inside an anonymous namespace?**
   Gives it internal linkage so internal helpers aren't exported from `libhugepage_arena.a` or prone to symbol collisions.
2. **Why use `std::snprintf` into a stack buffer instead of `std::string`?**
   `std::string` can allocate on the heap and throw `std::bad_alloc`, which would call `std::terminate()` inside a `noexcept` function. A 64-byte stack buffer has zero heap allocations and cannot throw.
3. **Why check `written >= sizeof(path)` after `std::snprintf`?**
   `snprintf` returns how many bytes *would* have been written excluding `'\0'`. Checking `>= sizeof(path)` catches truncation so we never pass a cut-off path to `access()`.
4. **Why must move assignment `munmap` before copying from `other`, and guard against `this == &other`?**
   Overwriting `data_` without unmapping leaks the previous mapping until process exit; without the self-move guard, `a = std::move(a)` unmaps its own live memory and nulls itself out.
5. **Why does `HugePageArena` reject unaligned sizes even when fallback is enabled?**
   Prevents silent 2 MiB / 1 GiB budget overruns and guarantees strict config correctness; fallback is only for runtime exhaustion (`ENOMEM`), not invalid requests.
