# Benchmarking Methodology & Results (Phase 6)

Reproducible measurements isolating **allocator overhead** and **page-size / dTLB impact** on `hugepage-arena-allocator`.

---

## 1. Test Environment

| Property | Value |
|---|---|
| **CPU** | `Intel(R) Core(TM) i5-4430 @ 3.00 GHz` (Haswell, 4 physical cores, no Hyper-Threading) |
| **Sockets / NUMA** | 1 socket, 1 NUMA node |
| **Caches** | L1d: 32 KiB/core · L1i: 32 KiB/core · L2: 256 KiB/core · L3: 6 MiB shared |
| **CPU Governor** | `performance` |
| **Pinned Core** | Logical CPU `3` (`taskset -c 3`) |
| **Kernel** | `Linux 7.3.10-6-omarchy x86_64` |
| **Compiler** | `g++ (GCC) 16.2.1` |
| **Build Flags** | CMake `Release` (`-O3 -DNDEBUG`, `-std=c++20`, no `-Ofast`) |
| **HugePages** | `vm.nr_hugepages = 64` (128 MiB of 2048 KiB HugeTLB pages) |
| **TSC Rate** | `2.993 cycles/ns` (calibrated against `CLOCK_MONOTONIC_RAW`) |

### Experimental Controls
- Warmup iterations before every timed measurement.
- Pre-allocated sample buffers (zero dynamic allocation inside measured loops).
- Compiler barrier (`asm volatile("" : : "r,m"(value) : "memory")`) prevents dead-code elimination.
- Pinned to physical core `3` via `taskset -c 3` (verified via `sched_getcpu()`).
- Initialization and prefaulting run outside timed steady-state loops.
- `benchmark_allocations` times **1,000-op batches** and divides by `1,000`, reducing the `rdtsc + lfence .. rdtscp + lfence` floor from ~`51 c/op` down to **`0.05 c/op`**. Percentiles therefore describe **per-op batch averages**, not individual single-call latencies.
- In Scenario A, `std::malloc(64)` is warmed with the **full 100,000 live allocations**, touched (1 byte per block) and freed with `mallopt(M_TRIM_THRESHOLD, -1)` so glibc retains prefaulted heap pages across rounds — matching the pre-faulted 16 MiB backing used by `MonotonicArena` and `std::pmr::monotonic_buffer_resource`.
- `benchmark_tlb` applies `madvise(..., MADV_NOHUGEPAGE)` on the 4 KiB arm so Transparent Huge Pages cannot confound the baseline.

---

## 2. How to Reproduce

```bash
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release
cmake --build build-release

# Allocator overhead (ordinary memory, 1,000-op batch averages, pinned to core 3)
taskset -c 3 ./build-release/benchmark_allocations

# Working-set sweep: 64 KiB -> 64 MiB (requires vm.nr_hugepages >= 32)
taskset -c 3 ./build-release/benchmark_tlb

# Hardware counters via perf stat (4 MiB and 32 MiB matched pairs)
perf stat -e dTLB-loads,dTLB-load-misses,LLC-load-misses,minor-faults \
  taskset -c 3 ./build-release/benchmark_tlb --mode=regular --size-kb=32768 --hops=10000000
perf stat -e dTLB-loads,dTLB-load-misses,LLC-load-misses,minor-faults \
  taskset -c 3 ./build-release/benchmark_tlb --mode=hugetlb --size-kb=32768 --hops=10000000
```

---

## 3. Allocator Overhead (`benchmark_allocations`)

> **Important:** All percentiles below are **per-op averages of 1,000-op batches** (1,000 batch samples per row; **not** single-call latencies).

### Timer Overhead Floor (Amortized Over 1,000-op Batch)
| Measurement | p50 (c/op) | p50 (ns/op) | p99 (c/op) | p99.9 (c/op) | max (c/op) |
|---|---:|---:|---:|---:|---:|
| empty pair / 1000 ops | 0.05 | 0.02 | 0.07 | 0.07 | 0.07 |

### Scenario A — Bump Allocation (64 B, align 64, 100k live × 10 rounds, `M_TRIM_THRESHOLD=-1`)
| Allocator | p50 (c/op) | p50 (ns/op) | p99 (c/op) | p99.9 (c/op) | max (c/op) |
|---|---:|---:|---:|---:|---:|
| `MonotonicArena::allocate` | **1.58** | **0.53** | 1.59 | 1.68 | 26.34 |
| `std::pmr::monotonic_buffer_resource` | 8.45 | 2.82 | 35.54 | 48.15 | 65.43 |
| `std::malloc(64)` *(alloc only, prefaulted)* | 45.07 | 15.06 | 76.55 | 105.42 | 105.42 |

### Scenario B — Pool Free+Alloc Churn (64 B, 1,024 live window, 1,000 × 1,000 ops)
| Allocator | p50 (c/op) | p50 (ns/op) | p99 (c/op) | p99.9 (c/op) | max (c/op) |
|---|---:|---:|---:|---:|---:|
| `FixedBlockPool` (ptr free+alloc) | **6.61** | **2.21** | 15.27 | 36.28 | 41.91 |
| `FixedBlockPool` (index free+alloc) | 13.63 | 4.55 | 42.00 | 49.73 | 54.20 |
| `std::free + std::malloc(64)` | 22.67 | 7.57 | 60.72 | 70.95 | 93.60 |
| `std::pmr::unsynchronized_pool_resource` | 130.06 | 43.45 | 233.93 | 307.73 | 363.27 |

*(Repeated run check: `FixedBlockPool` ptr `6.61–6.62 c/op`, index `13.63–14.18 c/op`, `malloc`/`free` `22.67–23.67 c/op`, `pmr` `130.06–130.15 c/op`.)*

### Honest Takeaways (Allocators)
1. **Batching reveals true costs hidden by single-op fencing:** `MonotonicArena::allocate` averages **`1.58 c/op` (0.53 ns)** — **5.3× faster** than `std::pmr::monotonic_buffer_resource` (`8.45 c/op`) and **28.5× faster** than prefaulted `malloc(64)` (`45.07 c/op`).
2. **Fairly warmed `malloc` is dramatically cleaner than cold `malloc`:** with 100k pre-warmed allocations and `M_TRIM_THRESHOLD=-1`, `malloc` p99/max dropped to `76.55` / `105.42 c/op` (and `22.67 c/op` in Scenario B `tcache` churn).
3. **`FixedBlockPool` pointer API beat index API under batching (`6.61` vs `13.63 c/op`):** `objdump` shows zero divisions in either loop (`shl`/`shr` by 6); both beat `malloc`/`free` (`22.67 c/op`) and `std::pmr::unsynchronized_pool_resource` (`130.06 c/op`).
4. **Why Scenario C (`_mm_clflush` cold test) was removed:** flushing only the allocator metadata struct without flushing the target slot and without including `malloc`/`pmr` was asymmetric.
5. *Note on batch `max` spikes:* Non-isolated cores (`isolcpus` / `nohz_full` not set) still take occasional timer ticks / OS interrupts.

---

## 4. Page-Size / dTLB Sweep (`benchmark_tlb`, 5,000,000 Hops)

Workload: randomized single-cycle 64-byte pointer-chase (defeats hardware prefetching). 4 KiB baseline uses `MADV_NOHUGEPAGE`.

| Working Set (KiB) | 4 KiB (`ns/hop`) | 2 MiB HugeTLB (`ns/hop`) | Speedup | Hardware regime (Haswell i5-4430) |
|---:|---:|---:|---:|---|
| 64 | 4.28 | 4.36 | **0.98×** | Fits in L2 cache & both L1 dTLBs — no huge-page win |
| 128 | 4.26 | 4.13 | 1.03× | Fits in L2 cache & both L1 dTLBs |
| 256 | 6.50 | 4.31 | **1.51×** | Hits 4 KiB L1 dTLB limit (`64 × 4 KiB = 256 KiB`) |
| 512 | 13.15 | 12.31 | 1.07× | Hits L3 cache; 4 KiB falls back to L2 STLB |
| 1,024 | 14.49 | 12.13 | 1.19× | Hits L3 cache |
| 2,048 | 16.54 | 13.03 | 1.27× | Hits L3 cache |
| **4,096** | **48.75** | **18.78** | **2.60×** | **Sweet spot:** inside 6 MiB L3, exceeds 4 MiB 4 KiB STLB |
| 8,192 | 90.98 | 77.06 | 1.18× | Past 6 MiB L3 — DRAM dominates; saves ~13.92 ns/hop |
| 16,384 | 90.25 | 83.91 | 1.08× | DRAM-bound |
| 32,768 | 94.42 | 85.84 | 1.10× | DRAM-bound; saves 8.58 ns/hop |
| 65,536 | 95.05 | 84.27 | 1.13× | DRAM-bound; saves 10.78 ns/hop |

---

## 5. Hardware Counters (`perf stat`, 10,000,000 Hops on Core 3)

### 4 MiB Working Set (Single Matched `perf stat` Run)
| Counter | 4 KiB Regular (`MADV_NOHUGEPAGE`) | 2 MiB HugeTLB | Comparison |
|---|---:|---:|---|
| `ns/hop` | 45.70 | **21.39** | **2.14× faster** |
| `dTLB-loads:u` | 11,149,373 | 11,141,354 | identical workload |
| `dTLB-load-misses:u` | 66,322 | **1,551** | **42.8× fewer misses** |
| `LLC-load-misses:u` | 4,120,695 | **1,220,164** | **3.38× fewer LLC misses** |
| `minor-faults:u` | 1,291 | **267** | **4.8× fewer faults** |

### 32 MiB Working Set (Single Matched `perf stat` Run — Pure TLB Effect)
| Counter | 4 KiB Regular (`MADV_NOHUGEPAGE`) | 2 MiB HugeTLB | Comparison |
|---|---:|---:|---|
| `ns/hop` | 93.70 | **85.24** | **-8.46 ns/hop** |
| `dTLB-loads:u` | 13,592,297 | 13,575,012 | identical workload |
| `dTLB-load-misses:u` | **8,793,669** (64.7%) | **1,418** (0.01%) | **6,201× fewer misses** |
| `LLC-load-misses:u` | 10,037,025 | 10,051,171 | identical (~10M DRAM misses) |
| `minor-faults:u` | 8,906 | **731** | **12.2× fewer faults** |

### Honest Takeaways (HugeTLB)
- **HugeTLB is *not* free magic at small sizes:** at 64 KiB, 2 MiB measured `0.98×` (tie with 4 KiB).
- **At 4 MiB**, the 10M-hop `perf stat` run measured **`2.14×`** (`45.70 → 21.39 ns/hop`) with `42.8×` fewer dTLB misses and `3.38×` fewer LLC misses (page-table walk traffic + random physical page coloring in the 6 MiB L3). The separate 5M-hop sweep measured `2.60×` (`48.75 → 18.78 ns/hop`).
- **At 32 MiB**, LLC misses are identical (`10.04M` vs `10.05M`), cleanly isolating the drop in `dTLB-load-misses` (`8.79M → 1,418`, `64.7% → 0.01%`) and **`-8.46 ns/hop`** saved!
- *Note:* `perf stat` counts cover the entire process (including `build_random_cycle` setup), which is why `minor-faults:u` reflects program startup + mapping setup rather than just the hot chase loop.
