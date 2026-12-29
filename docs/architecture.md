# hugepage-arena-allocator - Architecture Blueprint

> **Status:** Complete (`v1.0.0`) - Implemented, hardened, and benchmarked  
> **Target:** Linux x86-64, C++20, single-threaded deterministic low-latency workloads  
> **Host baseline (recorded 2026-12-28):** Linux `7.3.10-6-omarchy x86_64`, `g++ (GCC) 16.2.1`, supported huge page sizes `2048kB` (2 MiB) and `1048576kB` (1 GiB), `Hugepagesize: 2048 kB`, `HugePages_Total: 0`, `HugePages_Free: 0`.

---

## 1. Project Objective and Intended Use

A custom C++20 memory allocation stack on Linux x86-64 for workloads where **predictable latency, low allocation overhead, zero steady-state syscalls, and reduced dTLB pressure** matter more than general-purpose flexibility - specifically patterns like a market-data or frame-processing loop:

- **Short-lived scratch data** created during a processing cycle and discarded all at once (`MonotonicArena`).
- **Fixed-size, longer-lived objects** allocated and recycled individually out of order (`FixedBlockPool`).
- **Explicit HugeTLB backing memory** (`HugePageArena`) to keep the hot working set mapped with 2 MiB (or configurable) pages rather than 4 KiB pages.

This is *not* a drop-in replacement for `malloc`. Its value comes from exploiting constraints that general-purpose allocators cannot assume: known lifetimes, fixed sizes, bulk reset, explicit huge page residency, and single-threaded ownership.

---

## 2. Review of Technical Assumptions

1. **`HugePageArena` exposing "utilization" is a design smell.**
   If `HugePageArena` owns an `mmap` region and hands memory to `MonotonicArena` and `FixedBlockPool`, it cannot know how many bytes those allocators have actually used without coupling itself upward to them - or acting as a bump allocator itself. Keep utilization tracking in the allocators (`MonotonicArena`, `FixedBlockPool`), not the OS mapping owner.

2. **Explicit HugeTLB pages are stricter than `mmap` on 4 KiB pages.**
   - `mmap` length *and* `munmap` length must be exact multiples of the huge page size; `munmap` on a HugeTLB mapping fails with `EINVAL` otherwise.
   - Without `MAP_HUGE_*` flags, `MAP_HUGETLB` uses the system default (`Hugepagesize` in `/proc/meminfo`). Specifying `MAP_HUGE_2MB` / `MAP_HUGE_1GB` (or `log2(page_size) << MAP_HUGE_SHIFT`) explicitly is safer on kernels supporting multiple sizes.
   - `MAP_HUGETLB` pages are non-swappable and reserved against `HugePages_Free` at `mmap` time (`HugePages_Rsvd`), *not* necessarily faulted into the page tables until first touch unless prefaulted (or mapped with `MAP_POPULATE`).
   - If `vm.nr_overcommit_hugepages` is enabled, the kernel may allocate dynamic surplus huge pages via compaction, introducing latency jitter.

3. **Zero syscalls != zero page faults.**
   Even after `MAP_HUGETLB` reservation succeeds at startup, the first touch to each huge page causes a minor page fault (kernel trap to install the PMD entry and zero the page if needed). Zero steady-state faults requires **explicit prefaulting** before entering the hot path.

4. **The bump-pointer formula has three hidden assumptions.**
   ```
   aligned_offset = (offset + alignment - 1) & ~(alignment - 1)
   ```
   - `alignment` must be a **non-zero power of two**.
   - `offset + alignment - 1` can **overflow `std::size_t`** if `offset` is near `SIZE_MAX` (or if `alignment` is huge).
   - Aligning an *offset* only aligns the resulting *pointer* if the base address itself is already at least `alignment`-aligned. A 2 MiB-aligned `mmap` satisfies any reasonable alignment <= 2 MiB, **but** a sub-region slice might not unless guaranteed or pointer-aligned directly.

5. **Intrusive free lists and O(1) double-free detection conflict.**
   An intrusive free list stores the "next" link inside the unused block itself, achieving zero per-allocated-block overhead. When a block is allocated, the pool holds *no metadata* for it. O(1) double-free detection requires extra state (side bitmap, generation counter, or state byte); debug-only O(N) free-list scanning is an alternative.

6. **C++17 object lifetime semantics.**
   Allocators return raw storage, not live objects. For non-trivial types, `MonotonicArena::reset()` cannot run destructors automatically without tracking them (which breaks O(1) reset and adds metadata overhead). For `FixedBlockPool`, raw memory block management (`allocate`/`deallocate`) and typed object lifetimes (`create<T>`/`destroy`) should stay cleanly layered.

7. **2 MiB pages do not automatically mean better performance.**
   If a workload's working set fits inside the CPU's L1/L2 4 KiB dTLB reach, HugeTLB won't help - and could even look slightly worse on microarchitectures with fewer large-page L1 dTLB entries. Benchmarks must sweep working-set sizes from KiB to hundreds of MiB.

---

## 3. System Architecture

**Core principle:** `MonotonicArena` and `FixedBlockPool` do **not** depend on `HugePageArena`.

```text
+-------------------------------------------------------------------------+
|                        Linux HugeTLB Subsystem                          |
|                    (mmap / munmap, MAP_HUGETLB)                         |
+------------------------------------+------------------------------------+
                                     |
                                     v
+-------------------------------------------------------------------------+
|                             HugePageArena                               |
|        (owns mapping lifecycle, page size, fallback & prefault)         |
+------------------------------------+------------------------------------+
                                     |
                     non-owning std::span<std::byte>
                                     |
                   +-----------------+-----------------+
                   |                                   |
                   v                                   v
+-----------------------------------+ +-----------------------------------+
|           MonotonicArena          | |          FixedBlockPool           |
|   (O(1) bump alloc, O(1) reset)   | |  (intrusive uint32_t free list)   |
+-----------------------------------+ +-----------------------------------+
```

**Why this separation matters:**
- **Testability & Sanitizers:** AddressSanitizer does not automatically catch out-of-bounds bugs inside raw `mmap` slabs. Accepting any aligned `(void*, size_t)` region allows full ASan/UBSan testing on heap/stack memory, plus separate integration tests over `HugePageArena`.
- **Flexibility:** The same allocators work with one shared `HugePageArena` (sliced at startup), separate `HugePageArena` instances, or ordinary aligned memory in benchmarks (cleanly isolating *allocator overhead* from *huge-page TLB impact*).
- **Header hygiene:** `HugePageArena` isolates `<sys/mman.h>` and Linux macros inside a `.cpp` file. Neither allocator needs POSIX headers.

**Shared vs. Separate Arenas:**
Supported via composition rather than hard-coded choice:
- *One shared arena (sliced):* Saves a 2 MiB page when both allocators are small; keeps hot working set in fewer TLB entries. Risk: no hardware guard page between regions (overrun corrupts neighbor), shared NUMA node.
- *Separate arenas:* Clean failure isolation, independent lifetimes and destruction order, independent NUMA/page-size policies. Cost: 2 MiB rounding waste per arena.

---

## 4. Repository Structure

```text
hugepage-arena-allocator/
|-- include/
|   `-- hugepage_arena/
|       |-- fixed_block_pool.hpp   # Header-only fixed-size intrusive pool
|       |-- hugepage_arena.hpp     # Public interface for OS mapping owner (no <sys/mman.h>)
|       |-- monotonic_arena.hpp    # Header-only bump allocator
|       `-- slice.hpp              # Overflow-safe align_padding() and slice_aligned()
|-- src/
|   `-- hugepage_arena.cpp         # Linux mmap/munmap, HugeTLB discovery, prefaulting
|-- tests/
|   |-- test_fixed_block_pool.cpp
|   |-- test_hugepage_arena.cpp
|   |-- test_integration.cpp
|   `-- test_monotonic_arena.cpp
|-- benchmarks/
|   |-- benchmark_allocations.cpp  # 1,000-op batch averages vs malloc / pmr
|   `-- benchmark_tlb.cpp          # Working-set sweep (4 KiB vs 2 MiB HugeTLB)
|-- docs/
|   |-- README.md                  # Documentation index
|   |-- architecture.md            # This document & decisions log
|   |-- hardening.md               # Compiler flags, sanitizers, gdb/objdump
|   |-- benchmarking.md            # Methodology, system specs, raw results
|   |-- include/
|   |-- src/
|   `-- tests/
|-- CMakeLists.txt
|-- LICENSE
|-- README.md
|-- .clang-format
|-- .clangd
`-- .gitignore
```

---

## 5. Component Responsibilities and Contracts

### Component A: `HugePageArena`
- **Responsibility:** Own a single anonymous `mmap` region, expose base pointer, mapped size, actual backing page size, and HugeTLB status. Release via `munmap` on destruction.
- **Ownership:** Move-only RAII type. Non-copyable.
- **Key Configuration:**
  - Requested size (reject unaligned vs. round up to page-size multiple - see Decision #2).
  - Requested page size (default 2 MiB, validated against `/sys/kernel/mm/hugepages`).
  - **Fallback policy (explicit enum, never silent):**
    - `StrictHugeTLB`: fail if HugeTLB mapping cannot be obtained.
    - `FallbackToRegularPages`: explicitly retry with 4 KiB pages *only when opted in*, recording `is_huge_page() == false`.
  - **Prefault policy:** Explicit option (`None` vs `WriteZero` / `MAP_POPULATE`).
- **Inspection:** `data()`, `size()`, `page_size()`, `is_huge_page()`, `capacity_bytes()`. No per-object utilization tracking here.
- **Verification:** Confirm actual backing via `/proc/self/smaps` (`KernelPageSize`, `VmFlags: ht`) in tests.

### Component B: `MonotonicArena`
- **Responsibility:** O(1) bump-pointer allocation over a caller-owned `[base, base + size)` region, with arbitrary power-of-two alignment, overflow-safe bounds checking, and O(1) bulk reset.
- **Ownership:** Non-owning view of backing memory. Does *not* call `munmap` or `free`.
- **Core Operations:**
  - `allocate(size, alignment)` -> aligned `void*` or `nullptr` on exhaustion/overflow.
  - `reset()` -> reset cursor to `0` (trivially destructible contract).
  - Optional later: marker-based `save()` / `restore(marker)`.
  - Inspection: `used()`, `remaining()`, `capacity()`, `data()`.
- **Preconditions:** `base != nullptr` (unless `size == 0`), `alignment` is a non-zero power of two.
- **Syscalls:** Strictly zero in `allocate()` and `reset()`.

### Component C: `FixedBlockPool`
- **Responsibility:** O(1) allocate and free of uniform fixed-size blocks from a caller-owned `[base, base + size)` region without returning memory to the OS.
- **Ownership:** Non-owning view of backing memory. Non-copyable.
- **Configuration:** `block_size`, `block_alignment` (enforcing minimum size >= free-list link size and minimum alignment >= free-list link alignment; computing `stride = round_up(max(block_size, min_size), effective_alignment)`).
- **Core Operations:**
  - `allocate()` -> block pointer or `nullptr` if exhausted.
  - `deallocate(ptr)` -> return block to free list.
  - Inspection: `block_size()`, `block_stride()`, `capacity_blocks()`, `used_blocks()`, `available_blocks()`.
- **Lifetime layer:** Keep raw storage (`allocate`/`deallocate`) separate from optional typed construction/destruction wrappers (`create<T>`/`destroy`).

---

## 6. Design Decisions Log

| # | Decision | Status | Chosen Option | Rationale |
|---|---|---|---|---|
| 1 | Error reporting in `HugePageArena` | **Locked** | **B** - Factory + explicit error value/status | Works with `-fno-exceptions`; treats missing huge pages as an expected operational error; exposes exact `errno`. |
| 2 | Requested size rounding | **Locked** | **A** - Reject unaligned sizes | Strict, predictable huge-page budgets; prevents silently doubling 2 MiB / 1 GiB page usage. |
| 3 | Prefaulting mechanism | **Locked** | **C** - Explicit manual prefault policy (`None` / touch / zero-fill) | Deterministic cold-path page-table installation; avoids relying on best-effort `MAP_POPULATE`; lets Phase 6 measure lazy vs prefaulted. |
| 4 | Zero-sized allocation contract in `MonotonicArena` | **Locked** | **A** - Return `nullptr` | Simple, safe against accidental dereference; avoids duplicate non-null pointers. Callers must distinguish `size == 0` from OOM. |
| 5 | Debug vs Release validation & double-free policy in `FixedBlockPool` | **Locked** | **A** - Debug checks, Release zero-overhead caller contract | Keeps hot path minimal with no extra bitmap cache-line miss in production; catches misuse in debug/CI builds. |
| 6 | Free-list representation in `FixedBlockPool` | **Locked** | **B** - Intrusive `uint32_t` index | 4-byte minimum block size, trivial bounds check (`idx < block_count`), position-independent/relocatable (fits `itch-xsk` 32-bit slab indices & future shared-memory use). |
| 7 | Free-list initialization | **Locked** | **B** - Lazy high-water mark (bump first, recycle via LIFO free list) | O(1) startup even for huge slabs (e.g. `itch-xsk`); sequential packing keeps active working set compact. Safe because prefaulting (#3C) eliminates mid-burst page faults. Re-evaluate the extra branch in Phase 6 if measured. |
| 8 | Sub-region slicing / alignment ownership | **Locked** | **B** - Explicit aligned slicing helper (keeps `HugePageArena` pure) | Prevents overlap and accidental false sharing at slice boundaries; alignment configurable (64 B default, or 128 B for adjacent-cache-line prefetcher isolation in IPC workloads). |

**Language standard (Locked):** **C++20** - all three downstream projects target C++20, and `<bit>` (`std::has_single_bit`, `std::bit_ceil`) + `std::span<std::byte>` replace error-prone manual bit-twiddling and raw `(void*, size_t)` pairs cleanly.

- **Downstream reuse (`itch-xsk`, `shmbus-mc`, `ouch-risk-sim`):**
  - `itch-xsk`: 64-byte `OrderNode` slab with **32-bit slab indices** -> aligns directly with Decision #6B (`FixedBlockPool::allocate_index()`).
  - `shmbus-mc`: cross-process `MAP_SHARED` (`shm_open`/`memfd_create` + `mlock`) + `alignas(128)` -> `HugePageArena` stays `MAP_PRIVATE | MAP_ANONYMOUS`; `shmbus-mc` supplies its own shared region into the decoupled allocators + `slice_aligned(... CachePairSize)`.
  - `ouch-risk-sim`: zero-heap-allocation order slab pool -> aligns directly with `FixedBlockPool`.

---

## 7. Completed Milestones

| Phase | Objective | Summary |
|---|---|---|
| **0** | Design & Decisions | Locked Decisions #1-#8, C++20, and decoupled `std::span<std::byte>` architecture |
| **1** | `HugePageArena` | Verified on `HugePages_Total=0` (`ENOMEM`, `512 -> 0` faults) and `vm.nr_hugepages=4` (`smaps` `2048 kB` + `ht`, `1 -> 0` faults) |
| **2** | `MonotonicArena` + `slice.hpp` | 7/7 tests under `-Wsign-conversion`; `g++ -O2 -S` proves zero `call`/`syscall` (`reset()` = `movq $0, 16(%rdi); ret`) |
| **3** | `FixedBlockPool` | Clean across Debug, Release (`-O3 -DNDEBUG`), and `-fno-exceptions`; 8/8 tests incl. `fork()` abort checks and exception rollback |
| **4** | Integration | 4/4 tests on real 2048 KiB HugeTLB (shared sliced, separate arenas, 1,000-cycle sim, exhaustion/recovery) |
| **5** | Hardening | Zero warnings (`-Wsign-conversion` everywhere), ASan+UBSan clean; documented ASan 1:8 shadow-memory faults (`none=65 touch=63 zero=0`) |
| **6** | Benchmarking | `MonotonicArena` `1.58 c/op` (vs `45.07 c/op` prefaulted `malloc`), `FixedBlockPool` `6.61 c/op` ptr / `13.63 c/op` index (vs `22.67 c/op` `malloc`/`free`, `130.06 c/op` `pmr`), **2.14x** on 4 MiB `perf stat` (`2.60x` sweep), **6,201x** fewer dTLB misses at 32 MiB |

---

## 8. Testing and Benchmarking Strategy

### Testing
- Run `MonotonicArena` and `FixedBlockPool` unit tests on aligned heap buffers under ASan + UBSan so sanitizer redzones work.
- Add guarded `__asan_poison_memory_region` / `__asan_unpoison_memory_region` hooks for free/unallocated regions.
- Verify `HugePageArena` failure path unprivileged (`HugePages_Total=0` -> `StrictHugeTLB` fails cleanly; `FallbackToRegularPages` succeeds with `is_huge_page() == false`).
- Verify real 2 MiB mappings directly against `/proc/self/smaps` (`KernelPageSize: 2048 kB`, `VmFlags` containing `ht`).
- Prove zero syscalls in hot loops via `strace` or `perf stat -e syscalls:sys_enter_mmap,syscalls:sys_enter_munmap,page-faults`.
- Document sanitizer/Valgrind limitations with raw `MAP_HUGETLB` mappings.

### Benchmarking
Isolate two separate questions:
1. **Allocator overhead (same 4 KiB backing):** `MonotonicArena` vs `std::pmr::monotonic_buffer_resource` vs `malloc`/`free`; `FixedBlockPool` vs `std::pmr::unsynchronized_pool_resource` vs `malloc`/`free`.
2. **Page-size / TLB impact (same allocator):** 4 KiB backing vs 2 MiB HugeTLB (and optionally THP `MADV_HUGEPAGE`) across working-set sizes from KiB to hundreds of MiB.

Controls: CPU pinning, warmup passes, init/prefault timed separately from steady state, compiler barriers / `DoNotOptimize`, repeated runs reporting **median, p99, and p99.9**.

Metrics: latency (ns / cycles), throughput, memory overhead, `dTLB-load-misses`, `dTLB-loads`, `minor-faults`, `major-faults`, `L1-dcache-load-misses`, `LLC-load-misses`. Record CPU model, cache/dTLB topology, kernel, compiler/flags, governor/turbo state, and `/proc/meminfo` hugepage state.

---

## 9. Main Technical Risks and Failure Cases

| Risk | Consequence | Mitigation |
|---|---|---|
| Silent fallback to 4 KiB pages | Benchmarks lie; tail latency regresses silently | Explicit fallback enum; verify `KernelPageSize` in `/proc/self/smaps` |
| Unaligned `munmap` / partial unmap | `EINVAL`; leaked huge pages until process exit | Always pass exact stored `base` and page-rounded `mapped_size` to `munmap` |
| Insufficient `nr_hugepages` / fragmentation | Startup `ENOMEM` despite free regular RAM | Test failure path continuously; document huge page reservation |
| Arithmetic overflow in alignment/size math | Pointer escapes arena; silent corruption | Subtraction-based remaining-space checks; overflow-checked multiplication |
| Sub-region misalignment | Aligned offset != aligned pointer -> UB / fault | Align pointer address itself or enforce base alignment precondition |
| Dangling non-trivial objects on `reset()` | Resource leaks / UB on overwrite | Document trivial-destructibility; `static_assert` in typed helpers |
| Double-free / foreign ptr in `FixedBlockPool` | Cycles/corruption in intrusive free list | Debug-mode validation; explicit release-mode contract |
| Boundary overrun / false sharing in shared arena | Cross-allocator corruption or cache bouncing | Support separate arenas; align slices to >= 64 B; debug canaries |
| Benchmarking artifacts | DCE, frequency scaling, working set < dTLB reach | Separate init vs hot path, sweep sizes, inspect asm, record machine state |

---

## 10. Primary References

1. Linux Kernel HugeTLB Admin Guide: https://www.kernel.org/doc/html/latest/admin-guide/mm/hugetlbpage.html
2. Linux man pages: `mmap(2)`, `munmap(2)`, `getrlimit(2)`, `getrusage(2)`, `proc(5)`
3. C++ `std::align`: https://en.cppreference.com/w/cpp/memory/align
4. C++ `<memory_resource>`: `std::pmr::monotonic_buffer_resource`, `std::pmr::unsynchronized_pool_resource`
5. Host CPU/TLB discovery: `lscpu`, `getconf -a | grep CACHE`
