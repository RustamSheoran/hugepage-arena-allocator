# Walkthrough: `src/hugepage_arena.cpp` (Complete)

> Interview-ready, line-by-line reference explaining **what** each line in [`src/hugepage_arena.cpp`](../../src/hugepage_arena.cpp) does, **why** it exists, **what breaks without it**, and **how to defend it in an interview**.

---

## 1. Includes (Lines 1–10)

```cpp
// Lines 1–10
#include "hugepage_arena/hugepage_arena.hpp"

#include <linux/mman.h>
#include <sys/mman.h>
#include <unistd.h>

#include <bit>
#include <cerrno>
#include <cstdio>
#include <cstring>
```

- **`"hugepage_arena/hugepage_arena.hpp"`** — First on purpose (Google style). Proves the header compiles cleanly standalone without relying on headers included above it.
- **`<linux/mman.h>`** — Provides `MAP_HUGE_SHIFT` (bit offset for encoding huge page size into `mmap`'s `flags` integer).
- **`<sys/mman.h>`** — Provides `mmap()`, `munmap()`, `PROT_READ`, `PROT_WRITE`, `MAP_PRIVATE`, `MAP_ANONYMOUS`, `MAP_HUGETLB`, `MAP_FAILED`.
- **`<unistd.h>`** — Provides `access()`, `F_OK`, and `sysconf(_SC_PAGESIZE)`.
- **`<bit>`** — C++20 `std::has_single_bit()` and `std::countr_zero()`.
- **`<cerrno>`** — Per-thread `errno` set by Linux syscalls on failure.
- **`<cstdio>`** — `std::snprintf()` for zero-heap-allocation path formatting.
- **`<cstring>`** — `std::memset()` for `PrefaultPolicy::ZeroFill`.
- All OS headers stay strictly inside this `.cpp` file, never leaking into downstream headers.

---

## 2. Namespaces & Internal Helpers (Lines 12–14)

```cpp
namespace hugepage_arena {

namespace {
```

- Anonymous `namespace { ... }` (lines 14–68) gives all 4 helper functions **internal linkage** (private to `src/hugepage_arena.cpp`).
- **What breaks without it:** Helpers get exported into `libhugepage_arena.a` and can collide with same-named functions in downstream projects (`itch-xsk`, `shmbus-mc`, `ouch-risk-sim`).

---

## 3. `is_supported_huge_page_size` (Lines 16–28)

```cpp
bool is_supported_huge_page_size(std::size_t page_size) noexcept {
  if (page_size < 1024 || page_size % 1024 != 0) {
    return false;
  }

  char path[64]{};
  const int written = std::snprintf(path, sizeof(path), "/sys/kernel/mm/hugepages/hugepages-%zukB",
                                    page_size / 1024);
  if (written <= 0 || static_cast<std::size_t>(written) >= sizeof(path)) {
    return false;
  }
  return access(path, F_OK) == 0;
}
```

- Linux sysfs exposes supported huge page sizes under `/sys/kernel/mm/hugepages/hugepages-<KB>kB` (`2048kB` and `1048576kB` on this machine).
- Checking `page_size < 1024 || page_size % 1024 != 0` avoids division truncation (e.g., `1500 / 1024 == 1`).
- Stack buffer `char path[64]{};` avoids heap allocation (`std::string` could throw `std::bad_alloc`, causing `std::terminate()` inside `noexcept`).
- Checking `written <= 0 || static_cast<std::size_t>(written) >= sizeof(path)` catches truncation before passing `path` to `access()`.
- `access(path, F_OK) == 0` tests directory existence without pulling in `<filesystem>`.

---

## 4. `validate_options` (Lines 30–44)

```cpp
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

- Ordered cheapest-first (fail fast):
  1. Reject `size_bytes == 0`.
  2. Reject non-power-of-two `huge_page_size` (and `0`, since `std::has_single_bit(0) == false` — also prevents division by zero on the next check!).
  3. Reject sizes not divisible by `huge_page_size` (Decision #2A — strict huge-page budget, no silent rounding up).
  4. Reject sizes missing from `/sys/kernel/mm/hugepages` even if fallback is enabled (fallback is for runtime exhaustion `ENOMEM`, not invalid configs).

---

## 5. `huge_page_flag` (Lines 46–48)

```cpp
int huge_page_flag(std::size_t page_size) noexcept {
  return std::countr_zero(page_size) << MAP_HUGE_SHIFT;
}
```

- `mmap`'s `flags` packs ordinary flags in bits 0–25 and `log2(huge_page_size)` in bits 26–31 (`MAP_HUGE_SHIFT = 26`).
- Because `page_size` is already validated as a power of two:
  - `2 MiB` (`2^21`) -> `std::countr_zero` = `21` -> `21 << 26` (`MAP_HUGE_2MB`).
  - `1 GiB` (`2^30`) -> `std::countr_zero` = `30` -> `30 << 26` (`MAP_HUGE_1GB`).
- Both `21 << 26` and `30 << 26` fit cleanly inside a positive signed 32-bit `int`.

---

## 6. `prefault_region` (Lines 50–66)

```cpp
void prefault_region(std::byte* data, std::size_t size, std::size_t page_size,
                     PrefaultPolicy policy) noexcept {
  switch (policy) {
    case PrefaultPolicy::None:
      return;
    case PrefaultPolicy::TouchPages: {
      volatile std::byte* p = data;
      for (std::size_t offset = 0; offset < size; offset += page_size) {
        p[offset] = std::byte{0};
      }
      return;
    }
    case PrefaultPolicy::ZeroFill:
      std::memset(data, 0, size);
      return;
  }
}
```

- **Key Linux fact:** `mmap(..., MAP_HUGETLB)` *reserves* huge pages (`HugePages_Rsvd`), but physical page-table installation happens on **first touch**.
- **`None`:** Leaves pages lazy (first hot-path write pays a minor page fault).
- **`TouchPages`:** Writes 1 byte per `page_size` stride.
  - **`volatile` is essential:** without it, the compiler can eliminate writes to memory that is never read afterward (dead-store elimination).
  - Much faster than `ZeroFill` at startup because Linux already zero-fills anonymous pages on first fault for security.
- **`ZeroFill`:** `std::memset(data, 0, size)` touches every byte/cache line in the mapping and explicitly zeroes it.
- **NUMA note:** On multi-socket servers, run prefaulting on the pinned thread that will own the arena so Linux's first-touch policy allocates pages on the local NUMA node.

---

## 7. RAII Lifecycle (Lines 70–111)

- **Private constructor (lines 70–72):** Member initializer list in declaration order; callable only by `create()`.
- **Destructor (lines 74–78):** Calls `munmap(data_, size_)` only when `data_ != nullptr`. Uses the exact original pointer and page-rounded length (required for HugeTLB — unaligned `munmap` returns `EINVAL`).
- **Move constructor (lines 80–89):** Copies all 4 fields from `other`, then zeroes `other` (`nullptr`, `0`, `0`, `false`) so `other`'s destructor won't double-unmap.
- **Move assignment (lines 91–111):**
  1. Self-move guard (`if (this == &other) return *this;`).
  2. `munmap` `this`'s **old** mapping first (prevents leaking kernel huge pages until process exit!).
  3. Copy from `other`, reset `other`, return `*this`.

---

## 8. `HugePageArena::create` (Lines 113–152)

```cpp
CreateResult HugePageArena::create(const CreateOptions& options) noexcept {
  const ArenaError err = validate_options(options);
  if (err.code != ArenaErrorCode::Ok) {
    return {{}, err};
  }

  constexpr int kProt = PROT_READ | PROT_WRITE;
  constexpr int kBaseFlags = MAP_PRIVATE | MAP_ANONYMOUS;

  void* ptr = mmap(nullptr, options.size_bytes, kProt,
                   kBaseFlags | MAP_HUGETLB | huge_page_flag(options.huge_page_size), -1, 0);
  int saved_errno = (ptr == MAP_FAILED) ? errno : 0;
  bool is_huge = (ptr != MAP_FAILED);
  std::size_t actual_page_size = options.huge_page_size;

  if (ptr == MAP_FAILED && options.fallback == FallbackPolicy::FallbackToRegularPages) {
    ptr = mmap(nullptr, options.size_bytes, kProt, kBaseFlags, -1, 0);
    if (ptr == MAP_FAILED) {
      saved_errno = errno;
    } else {
      const long regular_page = sysconf(_SC_PAGESIZE);
      if (regular_page <= 0) {
        saved_errno = errno;
        munmap(ptr, options.size_bytes);
        return {{}, {ArenaErrorCode::MappingFailed, saved_errno}};
      }
      actual_page_size = static_cast<std::size_t>(regular_page);
      is_huge = false;
    }
  }

  if (ptr == MAP_FAILED) {
    return {{}, {ArenaErrorCode::MappingFailed, saved_errno}};
  }

  auto* bytes = static_cast<std::byte*>(ptr);
  prefault_region(bytes, options.size_bytes, actual_page_size, options.prefault);

  return {HugePageArena(bytes, options.size_bytes, actual_page_size, is_huge), {}};
}
```

- **Lines 114–117:** Validate first before making any syscall.
- **Lines 119–120:** `MAP_PRIVATE | MAP_ANONYMOUS` = process-local RAM mapping (`fd = -1`, `offset = 0`). *(Note: cross-process IPC like `shmbus-mc` requires `MAP_SHARED` + `shm_open`/`memfd_create` instead — intentionally separate!)*
- **Lines 122–126:** Attempt HugeTLB mapping first.
  - Check **`ptr == MAP_FAILED`**, never `!ptr` (`MAP_FAILED` is `(void*)-1`).
  - Save `errno` immediately so nothing overwrites it.
- **Lines 128–142:** Explicit fallback path — executes **only** if HugeTLB failed *and* caller passed `FallbackToRegularPages`.
  - Queries actual page size via `sysconf(_SC_PAGESIZE)`.
  - Checks `regular_page <= 0` before casting to `std::size_t` (prevents `-1` wrapping to `SIZE_MAX`); unmaps first on error so no memory leaks.
  - Records `is_huge = false` and `actual_page_size = regular_page` (never pretends 4 KiB pages are huge pages!).
- **Lines 144–146:** If `ptr` is still `MAP_FAILED`, return empty arena + `MappingFailed` + `saved_errno`.
- **Lines 148–151:** Prefault with **`actual_page_size`** (2 MiB stride for HugeTLB, 4 KiB stride for fallback), then return the valid `HugePageArena` + `Ok`.

---

## 9. Rapid-Fire Interview Questions

1. **Why check `ptr == MAP_FAILED` instead of `ptr == nullptr`?**
   `mmap(2)` returns `MAP_FAILED` (`(void*)-1`) on failure, not `nullptr`. Checking `!ptr` treats every failed mapping as a valid pointer!
2. **Why `volatile` inside `TouchPages`?**
   Prevents dead-store elimination so the compiler cannot delete writes to memory that is never read back in `prefault_region`.
3. **Why does `TouchPages` only write 1 byte per page instead of `memset`?**
   A page fault operates at full-page granularity (2 MiB for HugeTLB, 4 KiB for regular pages), and Linux already zeroes anonymous pages on first fault for security. Writing 1 byte per page installs the page-table entry without redundant writes.
4. **Why save `errno` immediately after `mmap` fails?**
   Any subsequent library or syscall (even logging or `munmap`) can overwrite `errno`.
5. **Why does `prefault_region` take `actual_page_size` instead of `options.huge_page_size`?**
   On 4 KiB fallback, striding by 2 MiB would only fault 1 out of every 512 regular pages, leaving 511 pages unfaulted!
6. **Why does `MAP_HUGETLB` not guarantee zero page faults by itself?**
   `mmap` reserves huge pages (`HugePages_Rsvd`), but the PMD page-table entry is still installed on first touch unless prefaulted.
