# Walkthrough: `include/hugepage_arena/hugepage_arena.hpp`

> Interview-ready, line-by-line reference explaining **what** each line in [`hugepage_arena.hpp`](../../include/hugepage_arena/hugepage_arena.hpp) is, **why** it exists, **what breaks without it**, and **how to defend it in an interview**.

---

## 1. Header Guard & Minimal Includes

```cpp
// Line 1
#pragma once

// Lines 3–4
#include <cstddef>
#include <span>
```

- **`#pragma once`:** Stops the preprocessor from pasting this header twice into the same translation unit (which causes redefinition errors). Non-standard in wording, universally supported by GCC/Clang/MSVC.
- **`#include <cstddef>`:** Brings in `std::size_t` (unsigned size/byte count) and `std::byte` (raw memory byte without accidental arithmetic or `char` string semantics).
- **`#include <span>`:** C++20 non-owning `(pointer, length)` view. Lets us hand out memory safely without loose pointer/size pairs.
- **What is intentionally *missing*:**
  - No `<sys/mman.h>` / `<linux/mman.h>` — OS headers and macros stay strictly inside `src/hugepage_arena.cpp` so downstream consumers compile faster and stay clean.
  - No `<iostream>`, `<string>`, or `<vector>` — zero unnecessary compile bloat, zero `std::ios_base::Init` static initializers, zero hidden heap allocations.
- **Interview point:** *"Header hygiene — every include is directly used by the public interface, and platform syscalls are hidden behind the `.cpp` boundary."*

---

## 2. Namespace & Default Page Size Constant

```cpp
// Line 6
namespace hugepage_arena {

// Line 8
inline constexpr std::size_t DefaultHugePageSize = 2ULL * 1024ULL * 1024ULL;
```

- **`namespace hugepage_arena`:** Prevents name collisions when downstream projects (`itch-xsk`, `shmbus-mc`, `ouch-risk-sim`) include this library.
- **`inline constexpr`:**
  - `constexpr` guarantees compile-time evaluation.
  - `inline` allows defining the variable directly in a header included by multiple `.cpp` files without triggering a multiple-definition linker error (ODR-safe since C++17).
- **`2ULL * 1024ULL * 1024ULL`:** `2,097,152` bytes (2 MiB). `ULL` avoids 32-bit signed integer overflow habits in byte math.
- **What breaks without it:** Using a plain `const std::size_t` or non-`inline` variable in a header can create duplicate definitions or per-TU copies; using `#define` ignores namespaces and scoping.

---

## 3. Configuration Enums (`enum class`)

```cpp
// Lines 10–13
enum class FallbackPolicy {
  StrictHugeTLB,
  FallbackToRegularPages,
};

// Lines 15–19
enum class PrefaultPolicy {
  None,
  TouchPages,
  ZeroFill,
};

// Lines 21–27
enum class ArenaErrorCode {
  Ok,
  InvalidSize,
  InvalidPageSize,
  UnsupportedHugePageSize,
  MappingFailed,
};
```

- **Why `enum class` instead of `enum` or `bool`:**
  - Scoped names don't leak into the namespace.
  - Cannot implicitly convert to `int` (prevents accidental bugs like comparing two unrelated enums).
  - Self-documenting call sites compared to mystery booleans (`create(size, true, false)`).
- **`FallbackPolicy`:** Forces callers to opt *in* to falling back to 4 KiB pages. Silent fallback in HFT hides catastrophic dTLB regressions during benchmarks or production.
- **`PrefaultPolicy`:** Makes first-touch physical backing an explicit, measurable choice:
  - `None`: lazy (first write on the hot path pays a minor page fault).
  - `TouchPages`: write 1 byte per page at startup (forces page-table install; Linux already zeroes anonymous pages on fault).
  - `ZeroFill`: write `0` across every byte (also warms pages and explicitly zeroes).
- **`ArenaErrorCode`:** Distinguishes programmer/config errors (`InvalidSize`, `InvalidPageSize`, `UnsupportedHugePageSize`) from OS runtime errors (`MappingFailed`).
- **Interview point:** *"Explicit policies prevent silent performance cliffs — e.g., never silently treating 4 KiB pages as huge pages."*

---

## 4. Error & Options Structs

```cpp
// Lines 29–32
struct ArenaError {
  ArenaErrorCode code = ArenaErrorCode::Ok;
  int sys_errno = 0;
};

// Lines 34–39
struct CreateOptions {
  std::size_t size_bytes = 0;
  std::size_t huge_page_size = DefaultHugePageSize;
  FallbackPolicy fallback = FallbackPolicy::StrictHugeTLB;
  PrefaultPolicy prefault = PrefaultPolicy::TouchPages;
};
```

- **`ArenaError`:** Combines our high-level `code` with Linux's raw `errno` (`sys_errno`), so callers know *both* which layer failed and whether Linux returned `ENOMEM` (no huge pages reserved), `EINVAL` (bad flag/alignment), etc.
- **`CreateOptions`:**
  - Safe HFT defaults: **`StrictHugeTLB`** (fail loudly if huge pages aren't available) and **`TouchPages`** (don't leave first-touch page faults on the hot path).
  - Default member initializers mean callers can construct `CreateOptions opts;` and only override what they need (or use C++20 designated initializers: `{.size_bytes = 4 * 1024 * 1024}`).
- **What breaks without `sys_errno`:** Returning only `bool` or `std::optional` throws away the exact kernel error needed to debug production startup failures.

---

## 5. Forward Declaration

```cpp
// Line 41
struct CreateResult;
```

- **Why it is here:** `HugePageArena::create(...)` returns `CreateResult`, and `CreateResult` stores a `HugePageArena` member by value.
- **Chicken-and-egg rule in C++:** A function *declaration* is allowed to name an incomplete return type (`struct CreateResult;`), while a struct *member* (`HugePageArena arena{};`) requires a complete type. Forward-declaring `CreateResult` here and defining it right after `HugePageArena` resolves the cycle cleanly.

---

## 6. `HugePageArena` — Lifecycle & Ownership (Move-Only RAII)

```cpp
// Lines 43–52
class HugePageArena {
 public:
  HugePageArena() noexcept = default;
  ~HugePageArena() noexcept;

  HugePageArena(const HugePageArena&) = delete;
  HugePageArena& operator=(const HugePageArena&) = delete;

  HugePageArena(HugePageArena&& other) noexcept;
  HugePageArena& operator=(HugePageArena&& other) noexcept;
```

Think of `HugePageArena` as a **unique ownership receipt** for one `mmap` region.

- **`HugePageArena() noexcept = default;`**
  Creates an empty, unmapped handle using the default member initializers (`nullptr`, `0`, `0`, `false`). Needed so `CreateResult` can hold an empty arena on failure.
- **`~HugePageArena() noexcept;`**
  Destructor — declared here, defined in `.cpp` (because it calls `munmap`). Calls `munmap` automatically when the object leaves scope (RAII). Marked `noexcept` because throwing from destructors risks `std::terminate`.
- **`= delete` on copy constructor & copy assignment:**
  Forbids `HugePageArena b = a;` at compile time.
  - **What breaks without this:** The compiler generates a shallow copy of `data_`, so **both** objects own the same pointer and call `munmap` on it twice (double-unmap bug / `EINVAL` / unmapping a newly reused address!).
- **Move constructor & move assignment (`&&`):**
  Transfers ownership from `other` to `this` and resets `other` to empty (`nullptr`, `0`, `0`, `false`).
  - Move assignment must also guard against self-move and `munmap` any existing mapping in `this` *before* overwriting `data_` (otherwise it leaks kernel huge pages until process exit!).
  - Marked `noexcept` so standard containers and callers can rely on non-throwing moves.
- **Interview point:** *"Rule of Five: custom destructor for an OS resource requires deleting copy ops and defining move ops (or using a unique handle wrapper)."*

---

## 7. Static Factory Method

```cpp
// Lines 54–55
  [[nodiscard]] static CreateResult create(
      const CreateOptions& options) noexcept;
```

- **Why a factory instead of a throwing constructor:**
  - Constructors cannot return error codes.
  - Many HFT codebases compile with `-fno-exceptions` to avoid unwind tables and unpredictable error-path latency.
  - Missing huge pages (`ENOMEM`) is an expected operational failure, not a programmer bug.
- **`static`:** Called on the class itself (`HugePageArena::create(opts)`) without needing an existing instance.
- **`[[nodiscard]]`:** Compiler warns if a caller forgets to check whether mapping succeeded.
- **`noexcept`:** Guarantees no exceptions escape.

---

## 8. Read-Only Accessors

```cpp
// Lines 57–71
  [[nodiscard]] std::byte* data() noexcept { return data_; }
  [[nodiscard]] const std::byte* data() const noexcept { return data_; }

  [[nodiscard]] std::span<std::byte> bytes() noexcept { return {data_, size_}; }
  [[nodiscard]] std::span<const std::byte> bytes() const noexcept {
    return {data_, size_};
  }

  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  [[nodiscard]] std::size_t page_size() const noexcept { return page_size_; }
  [[nodiscard]] bool is_huge_page() const noexcept { return is_huge_page_; }

  [[nodiscard]] explicit operator bool() const noexcept {
    return data_ != nullptr;
  }
```

- **`data()` (two overloads):**
  - Non-`const` arena returns writable `std::byte*`.
  - `const` arena returns read-only `const std::byte*`.
- **`bytes()` (two overloads):**
  - Returns `std::span<std::byte>` (`{data_, size_}`), carrying both pointer and length together.
  - This is the exact boundary handed into `MonotonicArena` and `FixedBlockPool` — keeping both allocators completely decoupled from `HugePageArena` and `mmap`.
- **`size()`, `page_size()`, `is_huge_page()`:**
  - Exposes the *actual* mapping facts (never lying about whether HugeTLB succeeded).
  - Intentionally **no** `used()` / `utilization()` here — tracking allocations belongs in the allocator layer, not the OS mapping owner.
- **`explicit operator bool()`:**
  - Allows `if (arena)` cleanly.
  - `explicit` prevents accidental implicit conversion to `bool`/`int` (e.g., `arena == 1` or `arena + 5` won't compile).

---

## 9. Private Constructor & State

```cpp
// Lines 73–80
 private:
  HugePageArena(std::byte* data, std::size_t size, std::size_t page_size,
                bool is_huge_page) noexcept;

  std::byte* data_ = nullptr;
  std::size_t size_ = 0;
  std::size_t page_size_ = 0;
  bool is_huge_page_ = false;
};
```

- **Private constructor:** Only `HugePageArena::create()` can construct a mapped instance. External callers cannot pass an arbitrary pointer and pretend `HugePageArena` owns it.
- **4 member variables (complete object state = 25 bytes, padded to 32 bytes):**
  - `data_` — exact base pointer returned by `mmap` (must be passed unchanged to `munmap`).
  - `size_` — exact byte length passed to `mmap` (must be passed unchanged to `munmap`).
  - `page_size_` — actual backing page size (`2 MiB`, `1 GiB`, or `4096` on fallback).
  - `is_huge_page_` — `true` only when `MAP_HUGETLB` actually succeeded.
- **Default member initializers (`= nullptr`, `= 0`, `= false`):** Guarantees a valid empty state and keeps `HugePageArena() noexcept = default;` completely safe.

---

## 10. `CreateResult`

```cpp
// Lines 83–90
struct CreateResult {
  HugePageArena arena{};
  ArenaError error{};

  [[nodiscard]] explicit operator bool() const noexcept {
    return error.code == ArenaErrorCode::Ok;
  }
};
```

- Bundles the returned arena and error status (clean C++20 alternative to `std::expected`, which arrived in C++23).
- `explicit operator bool()` lets callers write `if (!result)` cleanly.
- Notice: if `create()` fails, `result.arena` is safely empty (`data_ == nullptr`) and `result.error` holds the exact failure code and `errno`.

---

## 11. How a Caller Uses It

```cpp
hugepage_arena::CreateOptions opts{
    .size_bytes = 4ULL * 1024ULL * 1024ULL,  // 4 MiB
    .huge_page_size = hugepage_arena::DefaultHugePageSize,
    .fallback = hugepage_arena::FallbackPolicy::StrictHugeTLB,
    .prefault = hugepage_arena::PrefaultPolicy::TouchPages,
};

auto result = hugepage_arena::HugePageArena::create(opts);
if (!result) {
  // Handle failure using result.error.code and result.error.sys_errno
  return 1;
}

hugepage_arena::HugePageArena arena = std::move(result.arena);
std::span<std::byte> region = arena.bytes();
// Hand `region` to MonotonicArena or FixedBlockPool.
// When `arena` leaves scope, ~HugePageArena() calls munmap(data_, size_).
```

---

## 12. Rapid-Fire Interview Questions (and Crisp Answers)

1. **Why is `HugePageArena` non-copyable?**
   Because it uniquely owns an `mmap` region. Copying would cause two destructors to `munmap` the same address range. Move-only enforces single ownership.
2. **Why not throw exceptions in the constructor?**
   Low-latency/HFT codebases often build with `-fno-exceptions`, and missing huge pages (`ENOMEM`) is an expected operational error. A `static` factory returning `CreateResult` forces explicit error handling and preserves `errno`.
3. **Why keep `<sys/mman.h>` out of the header?**
   Minimizes compile times, avoids leaking POSIX/Linux macros into downstream headers, and decouples the public API from OS details.
4. **Why doesn't `HugePageArena` have a `used()` method?**
   Separation of responsibilities: `HugePageArena` only owns the OS mapping; `MonotonicArena` and `FixedBlockPool` track allocation utilization over a non-owning `std::span<std::byte>`.
5. **Why does `HugePageArena` expose `is_huge_page()` and `page_size()`?**
   So callers and tests never blindly assume HugeTLB succeeded when fallback is enabled—and can verify against `/proc/self/smaps`.
6. **Why make `PrefaultPolicy::TouchPages` the default instead of `None`?**
   `mmap(..., MAP_HUGETLB)` reserves huge pages at mapping time, but physical backing is still faulted in on first touch. Defaulting to `TouchPages` moves those minor page faults to startup (cold path) instead of the hot path.
